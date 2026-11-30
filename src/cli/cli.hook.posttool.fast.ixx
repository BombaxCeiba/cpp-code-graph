/**
 * @module cg.cli.hook.posttool.fast
 *
 * @brief 钩子家族搜索后钩子的快速标脏路径：活租约时只把文件入队并往钩子库
 *        写一条记录、立即收工；纯注释编辑的预定位；语料面点查。
 */
export module cg.cli.hook.posttool.fast;

import std;
import cg.util;
import cg.util.cstd;
import cg.db.hookjournal;
import cg.db.schema;
import cg.db.store;
import cg.db.query.stats;
import cg.cli.parse.model;
import cg.cli.layout;
import cg.cli.hook.text;
import cg.cli.hook.childproc;
import cg.cli.hook.edit;
import cg.cli.hook.symbol;
import cg.cli.hook.digest;
import cg.cli.hook.locate;
import cg.cli.hook.impact;
import cg.cli.hook.changes;
import cg.cli.hook.refs;

export namespace cg::cli
{
    namespace detail
    {
        /**
         * @brief 文件级门的语料面点查：被编辑文件是否已在目标库的 files 表
         *        （头文件同计——files 表收录全部语料文件，非仅 TU 主文件）。
         *
         * @internal 精确点查走 files.path_id 唯一索引（毫秒级）；未命中再付
         * 一次大小写折叠的全路径匹配（Claude 传来的 file_path 可能是模型
         * 自行拼的小写形态）。**刻意不做**查询侧的后缀兜底：后缀解析服务
         * 的是"用户输入的模糊定位"，而门判的是文件的字面身份——裸名后缀
         * 会把任何跨目录同名文件（别库的 main.cpp）误放行，门就失效了。
         */
        [[nodiscard]]
        auto corpus_gate_pass(
            cg::db::GraphStore& probe,
            const std::string&  norm) -> bool
        {
            if (probe.find_file(norm).has_value())
            {
                return true;
            }
            const std::string want = cg::util::path_compare_key(norm);
            for (const cg::db::FileRow& f : cg::db::all_files(probe))
            {
                if (cg::util::path_compare_key(f.path) == want)
                {
                    return true;
                }
            }
            return false;
        }

        /**
         * @brief 快速路径的一次编辑记进钩子库（写一条记录，自带开库）。
         *
         * @internal 展示路径或规范化路径为空时不写；钩子库不可写、坏了、
         *           被别的进程占着，一律静默放弃（钩子库单元带回结果分类，
         *           绝不抛出）：摘要只是汇报，索引入队可能已经成功。写入时
         *           刻取当下，老化以它为准。
         */
        inline void append_digest_entry(
            const std::string& db,
            const std::string& file,
            const std::string& norm,
            const EditSpan&    span,
            bool               need_queue)
        {
            (void)cg::db::hookjournal::append_entry(
                layout::hook_db_for(db),
                cg::db::hookjournal::EntryInput{
                    .norm = norm,
                    .path = file,
                    .span =
                        {span.have_line,
                         static_cast<std::int64_t>(span.line),
                         static_cast<std::int64_t>(span.lines),
                         span.comment_only},
                    .need_queue = need_queue,
                    .written_ms = cg::util::cstd::epoch_ms()});
        }

        /**
         * @brief PostToolUse 的快速标脏：有活租约时只把文件入队并往钩子库
         *        写一条记录，立即收工。
         *
         * @internal 先用一次短超时的只读快照问"批次是否在跑"。SQLite 单写者
         * + 引擎整批单事务意味着批次期间 INSERT 会一直等到 busy_timeout；把
         * 连接压到 150ms，入队失败就把那条记录标成"还没进队列"，绝不阻塞
         * 会话。
         * 入队之前先过文件级门（干活前先查语料面，而不是 update 跑完之后
         * 才发现文件不在库里白跑一遍）：库定位按会话 cwd 布局发现，跨仓库
         * 工作时被编辑文件可能根本不属于这个库（某废弃库实例积压 120 行
         * 孤儿队列的实证）——语料面外的文件立即拒收（一行 stderr +
         * enqueue-reject 审计）；工程文件跳过门走重采集联动（新入工程的
         * 文件经重捕获后由 update 侧的重查轮收编，见 cli.update 的
         * captured 分支）。门自身探测不到库（probe_failed）时保守放行：
         * 活库被长写者占住时绝不能把可能在语料面的编辑拒之门外。
         * @return true = 已处理完毕（调用方直接静默返回）；false = 无活租约
         *         且探测成功，走常规 update 路径。探测失败（打不开/读不了：
         *         可能正撞上长写者，也可能库损坏）时宁可诚实标脏也不赌
         *         "没有活租约"去派生一次可能长达 9 秒的 update——同样返回
         *         true（带标记的记录会在无活租约时并入队列并排空）。
         */
        [[nodiscard]]
        auto pt_fast_dirty(
            const std::string&  db,
            const std::string&  file,
            const std::string&  norm,
            const EditSpan&     span,
            const LayoutChoice& choice,
            bool                project_file) -> bool
        {
            const auto fast_start =
                cg::util::platform::process_elapsed_since_creation();
            bool probe_failed = false;
            try
            {
                cg::db::GraphStore probe{db, FAST_PROBE_BUSY_MS};
                if (!project_file && !corpus_gate_pass(probe, norm))
                {
                    // 立即拒收：一行 stderr（进宿主 hook 日志，不进注入
                    // 信封）+ enqueue-reject 审计行——误投当场留痕，绝不
                    // 入队白跑。审计失败静默（旁路尽力而为通道）。
                    std::println(
                        std::cerr,
                        "ccg hook: {} not in corpus of {} - event skipped",
                        clip_tail(display_path(file), 72),
                        choice.config);
                    (void)probe.log_coord_event(
                        cg::db::CoordEventInput{
                            .event = cg::db::CoordEvent::EnqueueReject,
                            .actor_holder = std::format(
                                "ccg-hook:pid:{}",
                                cg::util::platform::current_pid()),
                            .reason = "not-in-corpus",
                            .detail = std::format(
                                R"({{"config":"{}","file":"{}"}})",
                                choice.config,
                                norm),
                        });
                    return true;
                }
                const cg::db::ClaimSnapshot snapshot = probe.claim_snapshot();
                if (snapshot.live)
                {
                    bool queued = false;
                    if (cg::util::platform::process_elapsed_since_creation()
                            - fast_start
                        < FAST_PATH_ENQUEUE_DEADLINE)
                    {
                        try
                        {
                            probe.set_busy_timeout_ms(FAST_ENQUEUE_BUSY_MS);
                            const std::string* one = &norm;
                            probe.enqueue_pending(
                                std::span<const std::string>{one, 1});
                            queued = true;
                        }
                        catch (const std::exception&)
                        {
                            queued = false; // 绝不谎称已入队
                        }
                    }
                    append_digest_entry(db, file, norm, span, !queued);
                    return true;
                }
            }
            catch (const std::exception&)
            {
                probe_failed = true;
            }
            if (probe_failed)
            {
                append_digest_entry(db, file, norm, span, true);
                return true;
            }
            return false;
        }

        /** @brief 纯注释编辑的预定位产物（update 占库前算好的全部查询）。 */
        struct PtPreLocate
        {
            std::optional<FileSymbol> symbol;
            std::vector<FileSymbol>   same_line;
            std::optional<ImpactInfo> impact;
            std::optional<ImpactInfo> merged_impact;
            std::optional<ImpactInfo> owner_impact;
        };

        /**
         * @brief 纯注释编辑的预定位与预计算。
         *
         * @internal 注释编辑不动 uid/边：趁 update 尚未占用数据库，先用既有
         * 索引定位被编辑符号，并把影响面、字段所属类型代理、虚方法族视图
         * 一并算好。update 一旦超时 detach，后台写者会把后续每次查询拖到
         * busy_timeout（大库上可达数秒），那时不能再派生查询；这些预计算
         * 让注入在 detach 分支仍能指对符号并带上真实的直接消费者。
         */
        [[nodiscard]]
        auto pt_prelocate(
            HookQueryDb&       db,
            const std::string& file,
            const EditInfo&    edit) -> PtPreLocate
        {
            PtPreLocate pre;
            if (!edit.comment_only)
            {
                return pre;
            }
            pre.symbol = locate_edited_symbol(db, file, edit, &pre.same_line);
            if (pre.symbol.has_value()
                && !hook_deadline_reached(HOOK_IMPACT_TIMEOUT))
            {
                pre.impact = symbol_impact(
                    db,
                    *pre.symbol,
                    /*merge_family=*/false);
                const bool field_like = cg::db::is_value_like(pre.symbol->kind);
                const bool method_like =
                    cg::db::is_method_like(pre.symbol->kind);
                if (pre.impact->ok && pre.impact->direct == 0 && field_like
                    && !pre.symbol->parent.empty()
                    && !hook_deadline_reached(
                        HOOK_QUERY_TIMEOUT + HOOK_IMPACT_TIMEOUT))
                {
                    // 与主路径一致，用库内规范路径过滤：用户传来的
                    // 小写路径在 `query --file` 上是大小写敏感的。
                    pre.owner_impact = parent_record_impact(
                        db,
                        *pre.symbol,
                        pre.symbol->file.empty() ? file : pre.symbol->file);
                }
                // 虚方法/接口实现的消费者经基类派发，自身直接边为 0；
                // 这次族视图同样要在 detach 前算好。
                if (pre.impact->ok && pre.impact->direct == 0 && method_like
                    && !hook_deadline_reached(HOOK_IMPACT_TIMEOUT))
                {
                    pre.merged_impact = symbol_impact(db, *pre.symbol, true);
                }
            }
            return pre;
        }

        /** @brief PostToolUse 的 update 派生结论（含项目文件联动状态）。 */
        struct PtUpdate
        {
            bool started = true;
            bool queued = false;
            bool background = false;
            bool fallback_queued = false;
            /** @brief 重析规模注记（"重析 N TU（M TU 失败）…"，空 = 无）。 */
            std::string stale_note;
            /** @brief 项目文件联动结论（captured/busy/failed/untracked；空 =
             * 未触发）。
             */
            std::string refresh_state;
        };

        /**
         * @brief 派生一次 `ccg update` 并解析其 JSON 结论。
         *
         * @internal 预算只算一次：等待结束后再算会因已用时间增长而变小，
         * 日志也会与实际等待不符。宿主在 10s 会砍 hook；预算到点即放手，
         * 子进程不被杀死——索引更新在后台继续，注入只能基于既有索引。
         */
        auto pt_run_update(
            const Invocation&               inv,
            const std::string&              file,
            const std::vector<std::string>& db_args) -> PtUpdate
        {
            PtUpdate                 u;
            std::vector<std::string> args{"update", file, "--json"};
            args.insert(args.end(), db_args.begin(), db_args.end());
            const auto update_budget = hook_update_timeout();
            // ASCII 诊断（stderr 不进注入）：把实际等待预算与其基准
            // 一起打出，冷启动/负载下的预算收缩可直接核对。
            std::println(
                std::cerr,
                "ccg hook: wait budget {} ms (process age {} ms)",
                update_budget.count(),
                cg::util::platform::process_elapsed_since_creation().count());
            TimedChildJson update = run_child_json_timed(args, update_budget);
            if (!update.started)
            {
                // 子进程根本没孵化（CreateProcess/fork 失败、可执行路径
                // 不可得）。绝不谎报"已入库"：直接写队列让下一次 drain
                // 兜底，并在注入里明说索引更新未能启动。
                u.started = false;
                u.queued = true;
                u.fallback_queued = enqueue_pending_direct(inv, file);
                std::println(
                    std::cerr,
                    "ccg hook: index update could not be started - {}",
                    u.fallback_queued ? "file queued for the next drain"
                                      : "direct enqueue failed too");
            }
            else if (update.timed_out)
            {
                u.background = true;
                // 与"排队"同一后果：行号/引用须按盘上文本校正。
                u.queued = true;
                // ASCII 诊断（stderr 不进注入）：测试与运维都靠它确认
                // 走的是 detach 分支，而注入文本保持面向人的中文。
                std::println(
                    std::cerr,
                    "ccg hook: update still running after {} ms - "
                    "detached; refresh continues in the background",
                    update_budget.count());
            }
            else if (update.doc.has_value())
            {
                const auto claimed = update.doc->root().get("claimed");
                const auto queued = update.doc->root().get("queued");
                if (claimed.has_value() && claimed->is_bool()
                    && !claimed->as_bool().value_or(true) && queued.has_value()
                    && queued->is_number() && queued->as_int().value_or(0) > 0)
                {
                    // 活持有者/过期租约下 update 只入队；此时绝不能
                    // 声称“已入库”（注入基于既有索引）。
                    u.queued = true;
                }
                const auto stale = update.doc->root().get("stale");
                if (stale.has_value() && stale->is_number())
                {
                    u.stale_note =
                        std::format("重析 {} TU", stale->as_int().value_or(0));
                }
                const auto failed = update.doc->root().get("failed");
                if (failed.has_value() && failed->is_number()
                    && failed->as_int().value_or(0) > 0)
                {
                    u.stale_note += std::format(
                        "（{} TU 失败）",
                        failed->as_int().value_or(0));
                }
                // 延迟收敛：快速 update 把派发分析留给了收敛批，
                // 注入必须如实带上滞后事实（绝不静默）。
                const auto deferred =
                    update.doc->root().get("dispatchStaleFiles");
                if (deferred.has_value() && deferred->is_number()
                    && deferred->as_int().value_or(0) > 0)
                {
                    u.stale_note += std::format(
                        "，派发分析延后（滞后 {} 文件，ccg update "
                        "--drain 收敛）",
                        deferred->as_int().value_or(0));
                }
                // 项目文件联动结论（仅项目文件轮出现）。
                const auto refresh = update.doc->root().get("projectRefresh");
                if (refresh.has_value() && refresh->is_string())
                {
                    u.refresh_state = std::string{*refresh->as_string()};
                }
            }
            return u;
        }

        /** @brief 符号级注入的同文件文本证据（引用行与同名归属）。 */
        struct PtSymbolRefs
        {
            std::vector<TextReference> refs;
            std::vector<std::string>   same_name_owners;
            bool                       test_like = false;
        };

        /**
         * @brief 收集被编辑符号的同文件文本证据：引用行、同名多归属、
         *        gtest 用例判定。
         *
         * @internal 库内行号可能滞后于本次编辑：排除位（声明自身）按盘上
         *           实际声明行修正，多行声明的续行一并排除。
         */
        [[nodiscard]]
        auto collect_pt_refs(
            HookQueryDb&       db,
            const FileSymbol&  symbol,
            const EditInfo&    edit,
            std::int64_t       shown_line,
            const std::string& source_file,
            std::string_view   symbol_name,
            bool               field_like,
            bool               method_like,
            bool               update_queued) -> PtSymbolRefs
        {
            PtSymbolRefs out;
            // 名字以 `_Test` 结尾只是必要条件；只有磁盘声明行确实是
            // gtest 测试宏时才按“测试用例”措辞，避免误标手写类。
            out.test_like = looks_like_test_symbol(symbol);
            if (const auto text = read_text_file(source_file); text.has_value())
            {
                const auto        decl_lines = split_lines(*text);
                const std::size_t decl_line = static_cast<std::size_t>(
                    shown_line > 0 ? shown_line : symbol.line);
                if (out.test_like)
                {
                    out.test_like =
                        decl_line > 0 && decl_line <= decl_lines.size()
                        && is_test_macro_line(decl_lines[decl_line - 1]);
                }
                std::size_t exclude_line =
                    symbol.line > 0 ? static_cast<std::size_t>(symbol.line) : 0;
                if ((update_queued || edit.comment_only) && exclude_line > 0)
                {
                    // 库里的行号可能来自本次编辑之前：注释插入/删除
                    // 会把声明行整体挪动。按盘上实际声明行修正排除
                    // 位，否则符号自身的声明会被列成一条“引用”。
                    const std::size_t window =
                        3 + (edit.span.have_line ? edit.span.lines : 0);
                    if (const std::size_t actual = declaration_line_near(
                            *text,
                            symbol_name,
                            symbol.kind,
                            exclude_line,
                            window);
                        actual != 0)
                    {
                        exclude_line = actual;
                    }
                }
                // 只排除起始行会漏掉多行 enum/初始化器的续行（A#2 的
                // `Kind::None;`），必须排除整个声明区间。
                const std::size_t exclude_end = exclude_line != 0
                                                    ? declaration_range_end(
                                                          decl_lines,
                                                          exclude_line,
                                                          symbol.kind)
                                                    : 0;
                out.refs = same_file_reference_lines(
                    *text,
                    symbol_name,
                    exclude_line,
                    exclude_end,
                    4,
                    symbol.kind,
                    /*drop_declaration_like=*/edit.comment_only,
                    /*member_access_only=*/symbol.kind == "field");
            }
            // 同文件同名成员可能分属多个 owner（B#5 的两个
            // session_calls）；文本扫描不解析接收者类型，只能如实标注。
            if ((field_like || method_like) && !out.refs.empty()
                && !hook_deadline_reached(HOOK_QUERY_TIMEOUT))
            {
                const SymbolQuery declared = query_symbols(
                    db,
                    std::string{symbol_name},
                    basename_of(source_file));
                for (const FileSymbol& d : declared.symbols)
                {
                    if (d.name != symbol_name || d.line <= 0
                        || path_compare_key(d.file)
                               != path_compare_key(source_file))
                    {
                        continue;
                    }
                    // 同族同档：字段侧看值样集合，方法侧看可调用全集
                    // （自由函数与方法同档——同文件同名调用不区分归属）。
                    const bool same_kind = field_like
                                               ? cg::db::is_value_like(d.kind)
                                               : cg::db::is_callable(d.kind);
                    if (!same_kind)
                    {
                        continue;
                    }
                    const std::string owner =
                        !d.parent.empty() ? d.parent : d.qualified_name;
                    if (!owner.empty()
                        && std::ranges::find(out.same_name_owners, owner)
                               == out.same_name_owners.end())
                    {
                        out.same_name_owners.push_back(owner);
                    }
                }
            }
            return out;
        }

        /** @brief 把同名归属名逐个追加（最多 3 个，余量计"等 N 个"）。 */
        void append_owner_names(
            std::string&                    line,
            const std::vector<std::string>& same_name_owners)
        {
            std::size_t shown_owner = 0;
            for (const std::string& owner : same_name_owners)
            {
                if (shown_owner != 0)
                {
                    line += "、";
                }
                line += clip(owner, 32);
                if (++shown_owner >= 3)
                {
                    break;
                }
            }
            if (same_name_owners.size() > shown_owner)
            {
                line += std::format(" 等 {} 个", same_name_owners.size());
            }
        }

        /**
         * @brief 把同文件引用行段追加进注入行（逐行标注引用性质并附短片段）。
         *
         * @internal 读者不会再把行号误当成计数，也不必回文件确认那一行
         *           到底是什么；同名多归属的接收者类型未解析须如实标注。
         */
        void append_pt_symbol_refs(
            std::string&                      line,
            const std::vector<TextReference>& refs,
            const std::vector<std::string>&   same_name_owners,
            const FileSymbol&                 symbol,
            bool                              field_like,
            bool                              method_like)
        {
            if (refs.empty())
            {
                // 未建模的边界已在 direct==0 的主句里说过一次，
                // 这里不再重复同一句限定。
                if (symbol.kind == "field")
                {
                    line = std::format("{}；同文件未发现成员访问", line);
                }
                else if (field_like)
                {
                    line = std::format("{}；同文件未发现文本引用", line);
                }
                return;
            }
            if (symbol.kind == "field")
            {
                if (same_name_owners.size() > 1)
                {
                    line += std::format(
                        "；同文件同名成员访问（同名 {} 处：",
                        same_name_owners.size());
                    append_owner_names(line, same_name_owners);
                    line = std::format(
                        "{}；接收者类型未解析，以下可能属于其它结构体）: ",
                        line);
                }
                else
                {
                    line = std::format(
                        "{}；同文件成员访问（.name/->name）: ",
                        line);
                }
            }
            else if (field_like)
            {
                line = std::format(
                    "{}；同文件同名标识符（可能含同名局部变量）: ",
                    line);
            }
            else if (method_like && same_name_owners.size() > 1)
            {
                // B#10：同文件多个 LoadPlugin，`runtime.LoadPlugin`
                // 属于另一个类型；文本扫描不解析接收者，如实标注。
                line += std::format(
                    "；同文件同名调用（同名 {} 处：",
                    same_name_owners.size());
                append_owner_names(line, same_name_owners);
                line = std::format(
                    "{}；接收者类型未解析，以下可能属于其它类型）: ",
                    line);
            }
            else if (method_like)
            {
                // 即使本文件只声明了一个同名方法，`obj.Name(...)`
                // 的接收者仍可能指向别的类型（B#10 的 runtime.）。
                line = std::format(
                    "{}；同文件引用行（方法名；接收者类型未解析，可能属于其它"
                    "类型）: ",
                    line);
            }
            else
            {
                line = std::format("{}；同文件引用行: ", line);
            }
            for (std::size_t i = 0; i < refs.size(); ++i)
            {
                line += std::format(
                    "{}{}（{}",
                    i == 0 ? "" : "、",
                    refs[i].line,
                    reference_nature_label(refs[i].nature));
                if (i < 3 && !refs[i].snippet.empty())
                {
                    line = std::format("{}：{}", line, refs[i].snippet);
                }
                line = std::format("{}）", line);
            }
        }

        /**
         * @brief 追加字段所属类型的调用方代理段（类型级参考，非字段消费者）。
         *
         * @internal 字段的读取方不可直接解析；所属类型的调用方是一个诚实
         *           且常有用的代理（例如 IndexSummary 的读者）。预定位阶段
         *           已算好的结果直接复用：detach 之后派生查询只会撞上后台
         *           写者的 busy_timeout。
         */
        void append_pt_owner_proxy(
            std::string&                     line,
            HookQueryDb&                     db,
            const FileSymbol&                symbol,
            const std::string&               source_file,
            const std::optional<ImpactInfo>& pre_owner_impact,
            const std::optional<FileSymbol>& pre_symbol,
            bool                             field_like)
        {
            if (!field_like || symbol.parent.empty())
            {
                return;
            }
            std::optional<ImpactInfo> owner;
            if (pre_owner_impact.has_value() && pre_symbol.has_value()
                && pre_symbol->uid == symbol.uid)
            {
                owner = pre_owner_impact;
            }
            else if (!hook_deadline_reached(
                         HOOK_QUERY_TIMEOUT + HOOK_IMPACT_TIMEOUT))
            {
                owner = parent_record_impact(db, symbol, source_file);
            }
            if (owner.has_value() && owner->ok && owner->direct > 0)
            {
                line += std::format(
                    "；所属类型 {} 的调用方 {}（直接 {}；类型级参考，非字段消费"
                    "者）",
                    clip(symbol.parent, 48),
                    owner->impacted,
                    owner->direct);
                append_consumers(
                    line,
                    owner->direct_symbols,
                    source_file,
                    5,
                    "；类型级消费者: ");
                if (owner->direct > 5)
                {
                    line += std::format(" 等 {} 项", owner->direct);
                }
            }
        }
    } // namespace detail
} // namespace cg::cli
