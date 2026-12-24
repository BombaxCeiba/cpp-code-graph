/**
 * @module cg.cli.hook.digest
 *
 * @brief 钩子家族的摘要积压：钩子库里积压编辑的认领、基于最新库重算影响面、
 *        组装与一次性汇报，以及延迟收敛的触发探针。
 *
 * @internal 认领是钩子库里的一个短事务，恰好一个消费者能成功；
 *           发送前已认领，任何崩溃都只丢一轮结论、绝不重复注入。
 */
export module cg.cli.hook.digest;

import std;
import cg.util;
import cg.util.cstd;
import cg.db.hookjournal;
import cg.db.schema;
import cg.db.store;
import cg.cli.render.disclose;
import cg.cli.layout;
import cg.cli.hook.text;
import cg.cli.hook.childproc;
import cg.cli.hook.edit;
import cg.cli.hook.symbol;
import cg.cli.hook.locate;
import cg.cli.hook.impact;
import cg.cli.hook.changes;

export namespace cg::cli
{
    namespace detail
    {
        namespace fs = std::filesystem;

        // --------------------------------------------------------- hook 摘要
        // -- 批次期间积压的编辑结论：快速标脏只往钩子库写一条记录，
        // 立即返回；批次收敛后由 UserPromptSubmit（主通道）或下一次
        // PostToolUse（机会式）一次性汇报。
        inline constexpr std::size_t DIGEST_BUDGET = 1200;
        // 与本次编辑的常规影响面行合并进同一个 1200B 信封时，留给积压的上限。
        inline constexpr std::size_t  DIGEST_PTU_BUDGET = 900;
        inline constexpr std::size_t  DIGEST_MAX_FILES = 8;
        inline constexpr std::int64_t FAST_PROBE_BUSY_MS = 150;
        inline constexpr std::int64_t FAST_ENQUEUE_BUSY_MS = 150;
        inline constexpr auto         FAST_PATH_ENQUEUE_DEADLINE =
            std::chrono::milliseconds{700};
        inline constexpr auto DIGEST_UPS_DEADLINE =
            std::chrono::milliseconds{6000};
        inline constexpr auto DIGEST_PTU_DEADLINE =
            std::chrono::milliseconds{2500};
        inline constexpr auto DIGEST_IMPACT_TIMEOUT_UPS =
            std::chrono::milliseconds{1200};
        inline constexpr auto DIGEST_IMPACT_TIMEOUT_PTU =
            std::chrono::milliseconds{700};

        // ------------------------------------------------------- 摘要积压 --
        // 批次期间的编辑结论不走"边等边算"：快速路径只把（路径 + 编辑落点）
        // 写进主库旁边的钩子库（一个可以随时丢弃的小数据库，一次编辑一行），
        // 消费者在"无活租约 + pending_updates 为空"之后认领、基于最新库重算
        // 影响面，并一次性汇报。认领是钩子库里的一个短事务，恰好一个消费者
        // 能成功；发送前已认领，故任何崩溃都只会丢一轮结论，绝不重复注入。
        // 不改主库的表结构，也不写主库的写路径：主库的写锁会被后台索引批次
        // 长时间占着，伤不到钩子库。

        /** @brief 一个文件的最终结论（渲染与预算的输入）。 */
        struct DigestRow
        {
            std::string              path_display; // 相对路径或原样路径
            std::string              display; // 最终展示名（basename 或尾裁）
            std::string              norm;
            std::string              symbol; // 限定名（已裁剪）
            std::string              kind;
            std::int64_t             uid = 0;
            std::int64_t             direct = 0, transitive = 0, fan_in = 0;
            std::string              risk;
            std::vector<std::string> consumers; // 最多 2 个 "file:line name"
            bool                     tracked = true;
            std::string              note; // "影响面查询超时" 等
            /** @brief 派发分析滞后文件数（>0 时结论行的派发计数是旧数据）。 */
            std::int64_t dispatch_stale = 0;
        };

        enum class FlushMode
        {
            Poll,
            Opportunistic
        };

        /**
         * @brief 裁剪到至多 max 字节（UTF-8 码点安全，绝不产生非法序列）。
         *
         * @internal `clip` 会为省略号额外留 3 字节；预算约束下先让出这 3 字节，
         * 保证返回值严格 <= max。max 很小则直接按码点边界截断、不加省略号。
         */
        [[nodiscard]]
        inline auto clip_at_most(std::string_view s, std::size_t max)
            -> std::string
        {
            if (s.size() <= max)
            {
                return std::string{s};
            }
            if (max <= 3)
            {
                return std::string{utf8_trunc_bytes(s, max)};
            }
            return clip(s, max - 3);
        }

        /** @brief 同一规范化路径的全部待处理记录合并成的一组：展示路径与
         *        编辑落点取组内编号最大的一行（同一文件被多次编辑时，最新
         *        落点最可能对应读者关心的符号）。 */
        struct DigestGroup
        {
            std::string display;
            std::string norm;
            EditSpan    span;
        };

        /**
         * @brief 一条消费者标签：`file:line name`（名字中间省略保留套件）。
         *
         * @internal 影响面查询的两条来路（符号级 FileSymbol 与 changes JSON 的
         * 逐字段物化）共用同一裁剪口径；qualified 为空时退回 fallback 名。
         */
        [[nodiscard]]
        inline auto digest_consumer_label(
            std::string_view file,
            std::int64_t     line,
            std::string_view qualified,
            std::string_view fallback) -> std::string
        {
            std::string out;
            if (!file.empty() && line > 0)
            {
                out = std::format("{}:{} ", clip(basename_of(file), 32), line);
            }
            out += clip_middle(qualified.empty() ? fallback : qualified, 48);
            return out;
        }

        /** @brief FileSymbol 形态的消费者标签（限定名缺省退回短名）。 */
        [[nodiscard]]
        inline auto digest_consumer_label(const FileSymbol& symbol)
            -> std::string
        {
            return digest_consumer_label(
                symbol.file,
                symbol.line,
                symbol.qualified_name,
                symbol.name);
        }

        /** @brief 按相关性取最相关的前 max 个消费者标签（同文件优先）。 */
        [[nodiscard]]
        inline auto digest_consumers(
            std::vector<FileSymbol> consumers,
            const std::string&      edited_file,
            std::size_t             max) -> std::vector<std::string>
        {
            sort_consumers(consumers, edited_file);
            std::vector<std::string> out;
            cg::util::StringSet      seen;
            for (const FileSymbol& consumer : consumers)
            {
                const std::string key = consumer.uid != 0
                                            ? std::format("u:{}", consumer.uid)
                                            : consumer.qualified_name;
                if (!seen.insert(key).second)
                {
                    continue;
                }
                out.push_back(digest_consumer_label(consumer));
                if (out.size() >= max)
                {
                    break;
                }
            }
            return out;
        }

        /**
         * @brief 文件级回退：`ccg changes --depth 1` 的直接/传递/风险/消费者
         *        （进程内直连）。
         */
        [[nodiscard]]
        inline auto digest_file_fallback(
            HookQueryDb&       db,
            const std::string& display) -> DigestRow
        {
            DigestRow  row;
            const auto changes = hook_changes(db, display);
            if (!changes.has_value())
            {
                row.note = "影响面查询超时";
                return row;
            }
            if (!changes->any_known)
            {
                row.tracked = false;
                return row;
            }
            row.direct = changes->direct;
            row.transitive = changes->transitive;
            row.fan_in = changes->fan_in;
            row.risk = changes->risk;
            if (row.risk.empty() || row.risk == "UNKNOWN")
            {
                row.risk =
                    std::string{direct_risk_name(row.direct, row.fan_in)};
            }
            for (const HookChanges::Consumer& consumer : changes->consumers)
            {
                if (consumer.qualified_name.empty())
                {
                    continue;
                }
                row.consumers.push_back(digest_consumer_label(
                    consumer.file,
                    consumer.line,
                    consumer.qualified_name,
                    {}));
                if (row.consumers.size() >= 2)
                {
                    break;
                }
            }
            return row;
        }

        /**
         * @brief 一个认领组的结论：符号级优先，定位失败退回文件级。
         *
         * @internal 只在批次收敛后调用（最新 db）；钩子库从不缓存编辑时的
         * 影响面数字。符号级查询超时/失败也仍生成一行（note），消费掉该组，
         * 避免同一个文件被永久重试。
         */
        [[nodiscard]]
        inline auto compute_digest_row(
            const DigestGroup&        group,
            HookQueryDb&              db,
            std::chrono::milliseconds impact_margin) -> DigestRow
        {
            DigestRow row;
            row.norm = group.norm;
            row.path_display = display_path(group.display);
            EditInfo info;
            info.span = group.span;
            info.comment_only = group.span.comment_only;

            std::optional<FileSymbol> symbol;
            try
            {
                symbol = locate_edited_symbol(db, group.display, info, nullptr);
            }
            catch (const std::exception&)
            {
                symbol = std::nullopt;
            }
            if (symbol.has_value())
            {
                ImpactInfo impact;
                try
                {
                    impact = symbol_impact(
                        db,
                        *symbol,
                        /*merge_family=*/false,
                        impact_margin);
                }
                catch (const std::exception&)
                {
                }
                const bool method_like = cg::db::is_method_like(symbol->kind);
                if (impact.ok && impact.direct == 0 && method_like)
                {
                    try
                    {
                        ImpactInfo merged = symbol_impact(
                            db,
                            *symbol,
                            /*merge_family=*/true,
                            impact_margin);
                        if (merged.ok && merged.direct > impact.direct)
                        {
                            impact = std::move(merged);
                        }
                    }
                    catch (const std::exception&)
                    {
                    }
                }
                if (impact.ok)
                {
                    const std::string_view full =
                        symbol->qualified_name.empty()
                            ? std::string_view{symbol->name}
                            : std::string_view{symbol->qualified_name};
                    row.symbol = clip_middle(full, 60);
                    row.kind = symbol->kind;
                    row.uid = symbol->uid;
                    row.direct = impact.direct;
                    row.transitive = impact.transitive;
                    row.fan_in = impact.fan_in;
                    row.dispatch_stale = impact.dispatch_stale;
                    row.risk = std::string{
                        direct_risk_name(impact.direct, impact.fan_in)};
                    row.consumers = digest_consumers(
                        impact.direct_symbols,
                        group.display,
                        2);
                    return row;
                }
            }
            try
            {
                DigestRow fallback = digest_file_fallback(db, group.display);
                row.tracked = fallback.tracked;
                row.note = std::move(fallback.note);
                row.direct = fallback.direct;
                row.transitive = fallback.transitive;
                row.fan_in = fallback.fan_in;
                row.risk = std::move(fallback.risk);
                row.consumers = std::move(fallback.consumers);
            }
            catch (const std::exception&)
            {
                row.note = "影响面查询超时";
            }
            return row;
        }

        /** @brief 风险排序权重：CRITICAL > HIGH > MEDIUM > LOW > 无。 */
        [[nodiscard]]
        inline auto digest_risk_rank(std::string_view risk) -> int
        {
            if (risk == "CRITICAL")
            {
                return 4;
            }
            if (risk == "HIGH")
            {
                return 3;
            }
            if (risk == "MEDIUM")
            {
                return 2;
            }
            if (risk == "LOW")
            {
                return 1;
            }
            return 0;
        }

        /** @brief 一行结论的渲染（中文紧凑格式）。 */
        [[nodiscard]]
        inline auto render_digest_row(const DigestRow& row) -> std::string
        {
            std::string line = row.display + ": ";
            if (!row.tracked)
            {
                return line + "未被索引";
            }
            if (!row.note.empty())
            {
                return line + row.note;
            }
            if (!row.symbol.empty())
            {
                line += std::format(
                    "{}（{}）直接 {} / 传递 {} / 风险 {}",
                    row.symbol,
                    clip(row.kind, 20),
                    row.direct,
                    row.transitive,
                    row.risk);
            }
            else
            {
                line += std::format(
                    "文件级 直接 {} / 传递 {} / 风险 {}",
                    row.direct,
                    row.transitive,
                    row.risk);
            }
            if (!row.consumers.empty())
            {
                line = std::format("{}；最相关：", line);
                for (std::size_t i = 0; i < row.consumers.size(); ++i)
                {
                    if (i != 0)
                    {
                        line += ", ";
                    }
                    line += row.consumers[i];
                }
            }
            if (row.dispatch_stale > 0)
            {
                line += std::format(
                    "；派发分析滞后 {} 文件（虚调用计数含旧数据）",
                    row.dispatch_stale);
            }
            return line;
        }

        /**
         * @brief 去重（符号级 + 摘要级）并为幸存行计算展示名。
         *
         * @internal 展示名必须在摘要级去重之前算好：`render_digest_row` 以
         * `row.display` 开头，若此时仍为空，不同文件的“未被索引/文件级”结论
         * 会渲染成完全相同的文本而互相吞掉。摘要 key 再带上规范化路径，保证
         * “同一摘要”只在同一文件内合并，不同文件绝不会共享一条结论。
         *
         * @return 幸存行与被合并掉的重复行数（计入“等 N 项”）。
         */
        [[nodiscard]]
        inline auto finalize_digest_rows(std::vector<DigestRow> rows)
            -> std::pair<std::vector<DigestRow>, std::size_t>
        {
            // 符号级去重：uid 优先，其次限定名|kind，最后路径。
            std::vector<DigestRow>           unique;
            cg::util::StringMap<std::size_t> seen;
            std::size_t                      duplicates = 0;
            for (DigestRow& row : rows)
            {
                std::string key;
                if (row.uid > 0)
                {
                    key = std::format("u:{}", row.uid);
                }
                else if (!row.symbol.empty())
                {
                    key = std::format("s:{}|{}", row.symbol, row.kind);
                }
                else
                {
                    key = std::format("f:{}", row.norm);
                }
                const auto found = seen.find(key);
                if (found == seen.end())
                {
                    seen.emplace(std::move(key), unique.size());
                    unique.push_back(std::move(row));
                    continue;
                }
                ++duplicates;
                DigestRow& kept = unique[found->second];
                if (row.direct > kept.direct)
                {
                    kept = std::move(row);
                }
            }

            // 展示名：basename 重名时改用尾裁的相对路径。
            cg::util::StringMap<std::size_t> base_counts;
            for (const DigestRow& row : unique)
            {
                ++base_counts[basename_of(row.path_display)];
            }
            for (DigestRow& row : unique)
            {
                const std::string base = basename_of(row.path_display);
                row.display = base_counts[base] > 1
                                  ? clip_tail(row.path_display, 40)
                                  : base;
            }

            // 摘要级去重：同一路径上渲染文本完全相同只留一行。
            std::vector<DigestRow> final_rows;
            cg::util::StringSet    texts;
            for (DigestRow& row : unique)
            {
                const std::string key = std::format(
                    "{}\n{}",
                    row.norm.empty() ? row.path_display : row.norm,
                    render_digest_row(row));
                if (!texts.insert(key).second)
                {
                    ++duplicates;
                    continue;
                }
                final_rows.push_back(std::move(row));
            }
            return {std::move(final_rows), duplicates};
        }

        /**
         * @brief 组装一条有界的批量结论。
         *
         * @internal 先留出尾部“等 N 项”的字节，再逐行追加；放不下的行计入
         * omitted，读者仍知道真实规模。所有裁剪走码点边界（`clip_at_most`），
         * 非法 UTF-8 会让整条 JSON 注入失败。omitted 的位数会改变后缀长度，
         * 因此迭代到稳定（最多 4 轮）。
         */
        [[nodiscard]]
        inline auto assemble_digest(
            const std::vector<DigestRow>& rows,
            std::size_t                   omitted,
            std::size_t                   budget) -> std::string
        {
            const std::string header =
                std::format("[ccg] 批次完成：{} 个文件", rows.size());
            std::size_t total_omitted = omitted;
            std::size_t used = 0;
            std::string body;
            for (int pass = 0; pass < 4; ++pass)
            {
                const std::string suffix =
                    total_omitted > 0 ? std::format(" 等 {} 项", total_omitted)
                                      : std::string{};
                const std::size_t head_budget =
                    budget > suffix.size() ? budget - suffix.size() : 0;
                body = clip_at_most(
                    header,
                    std::min<std::size_t>(160, head_budget));
                used = 0;
                for (const DigestRow& row : rows)
                {
                    std::string line = "\n" + render_digest_row(row);
                    line = clip_at_most(line, 260);
                    if (body.size() + line.size() > head_budget)
                    {
                        break;
                    }
                    body += line;
                    ++used;
                }
                const std::size_t next = omitted + (rows.size() - used);
                if (next == total_omitted)
                {
                    break;
                }
                total_omitted = next;
            }
            const std::string suffix =
                total_omitted > 0 ? std::format(" 等 {} 项", total_omitted)
                                  : std::string{};
            // 最后一轮之后 body 可能与最终 suffix 的预算差一个数量级（位数
            // 增长）；再按最终预算裁一次，保证总字节严格 <= budget。
            const std::size_t head_budget =
                budget > suffix.size() ? budget - suffix.size() : 0;
            if (body.size() > head_budget)
            {
                body = clip_at_most(body, head_budget);
            }
            return body + suffix;
        }

        /**
         * @brief 延迟收敛的触发探针：队列已收敛但派发数据滞后时派生一次
         *        detach 的 `ccg update --drain`（其尾部跑收敛批）。
         *
         * @internal 独立于钩子摘要的冲刷：钩子库文件不存在时冲刷在入口就
         * 静默返回，而派发收敛的触发绝不能依赖钩子库里是否曾经有过记录。
         * 活租约在场（正在跑的 update/drain）即静默返回——持有者无论如何会
         * 覆盖；重复派生至多浪费一次毫秒级的空转（claim_update 失败即退出
         * 0）。所有失败路径静默（探针绝不阻塞会话）。
         */
        inline void maybe_detach_dispatch_drain(const LayoutChoice& choice)
        {
            try
            {
                cg::db::GraphStore probe{choice.db, FAST_PROBE_BUSY_MS};
                if (probe.claim_snapshot().live)
                {
                    return;
                }
                // 协调事件的老化（7 天/万行）挂在活租约判断之后：有活租约时
                // 老化下一轮再来。它在每次用户输入与会话开始都会走到，本来
                // 就要开主库；无人值守的长会话里没有用户输入，这张表要到下
                // 一次输入或会话开始才老化。复用本条探测连接，空扫描微秒级；
                // 失败静默。
                (void)probe.coord_events_age(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::hours{24 * 7})
                        .count(),
                    10'000);
                const std::int64_t parsed =
                    cg::util::parse_bounded(probe.meta("dispatch_stale"), 0);
                if (parsed <= 0)
                {
                    return;
                }
                std::vector<std::string> args{
                    "update",
                    "--drain",
                    "--json",
                    "-o",
                    choice.root,
                    "--config",
                    choice.config};
                (void)run_child_json_timed(args, std::chrono::milliseconds{0});
            }
            catch (const std::exception&)
            {
            }
        }

        /**
         * @brief 旧版积压目录还在就整个删掉：一个文件都不读，删不掉就留着
         *        下次再试。只在冲刷入口做。
         *
         * @internal 升级那一刻还没汇报的旧记录就此丢弃，只丢不重：带"还没
         *           进队列"标记的那些编辑要靠下一次编辑同一个文件或手动
         *           跑一次更新补上。
         */
        inline void remove_legacy_digest_dir(const std::string& db)
        {
            std::error_code ec;
            const fs::path  legacy = layout::legacy_digest_dir_for(db);
            if (fs::exists(legacy, ec) && !ec)
            {
                std::error_code removed;
                (void)fs::remove_all(legacy, removed);
            }
        }

        /**
         * @brief 让路判定：一分钟内最新的认领者不是自己、且它的进程还活着
         *        就让路（"取不到消费者锁就立刻返回"的等价物）。
         *
         * @internal 进程探活只在冲刷入口做，认领事务里只复查"入口时有没
         *           有没见过的别人的认领"。记号里解析不出进程号时不让路
         *           （无信息不让路）；进程号被别的进程重用时最多让路一
         *           分钟（时间窗兜住）。钩子库读不出认领者时按让路处理。
         * @return true = 让路（本轮静默）。
         */
        [[nodiscard]]
        inline auto digest_should_yield(
            cg::db::hookjournal::Journal&          journal,
            const cg::db::hookjournal::EntryState& entry,
            std::int64_t                           now_ms) -> bool
        {
            if (entry.recent_claims == 0)
            {
                return false;
            }
            const auto claimant = journal.recent_claimant(
                now_ms - cg::db::hookjournal::claim_window_ms);
            if (!claimant)
            {
                return true;
            }
            if (!claimant->has_value())
            {
                return false;
            }
            const std::int64_t pid =
                cg::db::hookjournal::claimant_pid(**claimant);
            return pid > 0 && pid != cg::util::platform::current_pid()
                   && cg::util::platform::process_alive(pid);
        }

        /**
         * @brief 队列没收敛的这一轮：把上限之内带"还没进队列"标记的路径并
         *        入主库队列，入队成功才清标记；轮询模式另外脱离派生一次
         *        排空。
         *
         * @internal 与主库之间没有跨库的事务。入队成功而标记没清，下一轮
         *           会再入一次队（按主键去重，无害）随后清标记；入队失败则
         *           标记照旧，行留到下一轮重试。立即派生：不等待、不终止，
         *           后台更新自己跑完。
         */
        inline void digest_merge_flagged(
            const LayoutChoice&                    choice,
            cg::db::hookjournal::Journal&          journal,
            const cg::db::hookjournal::EntryState& entry,
            FlushMode                              mode)
        {
            if (entry.flagged > 0)
            {
                const auto paths = journal.drain_paths(entry.upper_bound);
                if (paths.has_value() && !paths->empty())
                {
                    try
                    {
                        cg::db::GraphStore store{choice.db, 300};
                        store.enqueue_pending(*paths);
                        (void)journal.clear_flags(
                            entry.upper_bound,
                            entry.epoch);
                    }
                    catch (const std::exception&)
                    {
                    }
                }
            }
            if (mode == FlushMode::Poll)
            {
                std::vector<std::string> args{
                    "update",
                    "--drain",
                    "--json",
                    "-o",
                    choice.root,
                    "--config",
                    choice.config};
                (void)run_child_json_timed(args, std::chrono::milliseconds{0});
            }
        }

        /**
         * @brief 积压 flush：认领钩子库里的记录、基于最新库重算、组装一条
         *        结论。
         *
         * @param shared 调用方已有的查询会话（posttooluse 传入，全处理器共用一
         *               次开库）；空则认领成功后自开一份。
         *
         * @return 注入的文本；nullopt = 静默返回（调用方必须零 stdout）。以下
         *         情形静默：钩子库文件不存在、库打不开或结构不符、没有待处
         *         理的记录、一分钟内有别人的认领且认领者进程还活着、仍有活
         *         租约、队列尚未收敛。钩子库的任何失败都不向标准错误打印。
         *         已认领的行在发出后由 digest_flush_done 删除。
         *
         * @internal 步骤严格有序：旧目录在就删 → 探测库文件 → 入口取五个数
         * → 没有待处理就返回（有已认领的行时顺手老化）→ 让路判定（进程探
         * 活只在这一步做）→ 快照 → 活租约即退出 → 队列未收敛或上限之内有
         * 没进队列的行：入队、清标记、（Poll）派生一次 drain 后退出 → 认领
         * 事务取上限之内最早的至多 DIGEST_MAX_FILES 组 → 在截止前计算，没
         * 算到的组放回 → 去重 → 组装。认领先于发送；认领后崩溃的行一小时
         * 后老化，绝不重放："绝不重复注入"优先于"绝不丢失"。没有待处理与
         * 让路两条分支全程不开主库。
         */
        [[nodiscard]]
        inline auto hook_digest_flush(
            const LayoutChoice& choice,
            FlushMode           mode,
            std::size_t         budget,
            HookQueryDb*        shared = nullptr) -> std::optional<std::string>
        {
            try
            {
                remove_legacy_digest_dir(choice.db);
                const std::string hook_db = layout::hook_db_for(choice.db);
                std::error_code   ec;
                if (!fs::is_regular_file(hook_db, ec) || ec)
                {
                    return std::nullopt;
                }
                auto journal =
                    cg::db::hookjournal::Journal::open_for_read(hook_db);
                if (!journal)
                {
                    return std::nullopt;
                }
                const std::int64_t now_ms = cg::util::cstd::epoch_ms();
                const auto         entry = journal->entry(now_ms);
                if (!entry)
                {
                    return std::nullopt;
                }
                if (entry->pending == 0)
                {
                    if (entry->claimed > 0)
                    {
                        (void)journal->age(now_ms);
                    }
                    return std::nullopt;
                }
                if (digest_should_yield(*journal, *entry, now_ms))
                {
                    return std::nullopt;
                }

                std::optional<cg::db::ClaimSnapshot> snapshot;
                try
                {
                    cg::db::GraphStore probe{choice.db, FAST_PROBE_BUSY_MS};
                    snapshot = probe.claim_snapshot();
                }
                catch (const std::exception&)
                {
                    return std::nullopt;
                }
                if (snapshot->live)
                {
                    return std::nullopt; // 仍在跑则静默
                }
                if (!snapshot->pending.empty() || entry->flagged > 0)
                {
                    // 队列还没被任何更新者收敛：本轮不注入，先让它变干净。
                    digest_merge_flagged(choice, *journal, *entry, mode);
                    return std::nullopt;
                }

                // 认领事务：老化、核对库代号、复查入口时没见过的别人的认
                // 领、数总组数、认领上限之内最早的至多八组并读回。先后由
                // 组内最小编号决定；复查到就回滚、本轮让路。
                auto claimed = journal->claim(
                    *entry,
                    cg::db::hookjournal::claimant_token(),
                    now_ms,
                    DIGEST_MAX_FILES);
                if (!claimed || claimed->groups.empty())
                {
                    return std::nullopt;
                }
                // 测试注入（生产零开销：无环境变量即什么都不做）：认领事
                // 务提交之后、第一组结论计算之前硬崩——"认领后、发出前崩溃
                // 不重复注入"的精确现场。
                if (cg::util::cstd::get_env("CCG_TEST_CRASH_AFTER_DIGEST_CLAIM")
                        .has_value())
                {
                    // 不展开栈、不刷新输出。MSVC Debug 的 abort 可能等待
                    // 交互式报告，导致测试等不到认领者退出。
                    std::_Exit(3);
                }

                std::size_t omitted =
                    claimed->total_groups - claimed->groups.size();
                const auto impact_margin = mode == FlushMode::Poll
                                               ? DIGEST_IMPACT_TIMEOUT_UPS
                                               : DIGEST_IMPACT_TIMEOUT_PTU;
                const auto deadline = mode == FlushMode::Poll
                                          ? DIGEST_UPS_DEADLINE
                                          : DIGEST_PTU_DEADLINE;
                const auto started =
                    cg::util::platform::process_elapsed_since_creation();
                // 结论计算共用调用方的查询会话（无则自开）；一次开库服务全组。
                HookQueryDb own;
                if (shared == nullptr)
                {
                    own = open_hook_query_db(choice.db);
                }
                HookQueryDb& db = shared != nullptr ? *shared : own;

                std::vector<DigestRow> rows;
                std::size_t            computed = 0;
                for (; computed < claimed->groups.size(); ++computed)
                {
                    if (cg::util::platform::process_elapsed_since_creation()
                            - started
                        >= deadline)
                    {
                        break;
                    }
                    const cg::db::hookjournal::Group& got =
                        claimed->groups[computed];
                    DigestGroup group;
                    group.display = got.path;
                    group.norm = got.norm;
                    group.span.have_line = got.span.have_line;
                    group.span.line = static_cast<std::size_t>(got.span.line);
                    group.span.lines =
                        static_cast<std::size_t>(got.span.nlines);
                    group.span.comment_only = got.span.comment_only;
                    rows.push_back(
                        compute_digest_row(group, db, impact_margin));
                }
                if (computed < claimed->groups.size())
                {
                    // 截止：没算到的组（连同触发截止的这一组）放回待处
                    // 理，下一轮再报。
                    std::vector<std::string> rest;
                    for (std::size_t j = computed; j < claimed->groups.size();
                         ++j)
                    {
                        rest.push_back(claimed->groups[j].norm);
                    }
                    (void)journal->release(
                        cg::db::hookjournal::claimant_token(),
                        rest);
                    omitted += claimed->groups.size() - computed;
                }

                auto [final_rows, duplicates] =
                    finalize_digest_rows(std::move(rows));
                omitted += duplicates;

                std::ranges::sort(
                    final_rows,
                    [](const DigestRow& a, const DigestRow& b)
                    {
                        const int ra = digest_risk_rank(a.risk);
                        const int rb = digest_risk_rank(b.risk);
                        if (ra != rb)
                        {
                            return ra > rb;
                        }
                        if (a.direct != b.direct)
                        {
                            return a.direct > b.direct;
                        }
                        return a.path_display < b.path_display;
                    });

                return assemble_digest(final_rows, omitted, budget);
            }
            catch (const std::exception&)
            {
                return std::nullopt;
            }
        }

        /**
         * @brief 发送完成后的清理：删掉自己认领的全部行（重新开一次钩子
         *        库）。
         *
         * @internal 失败静默：残留的已认领行一小时后老化，绝不重放；结论
         *           已经发出一次，只丢不重。
         */
        inline void digest_flush_done(const LayoutChoice& choice)
        {
            auto journal = cg::db::hookjournal::Journal::open_for_read(
                layout::hook_db_for(choice.db));
            if (!journal)
            {
                return;
            }
            (void)journal->delete_claimed(
                cg::db::hookjournal::claimant_token());
        }
    } // namespace detail
} // namespace cg::cli
