/**
 * @module cg.cli.hook.posttooluse
 *
 * @brief 钩子家族的搜索后处理器 `ccg hook posttooluse` 与影响面汇报；
 *        用户提示提交处理器 `ccg hook userpromptsubmit`
 *        （与搜索后钩子共用摘要汇报流程）。
 */
export module cg.cli.hook.posttooluse;

import std;
import cg.util;
import cg.db.schema;
import cg.cli.parse.model;
import cg.cli.layout;
import cg.cli.hook.lookup;
import cg.cli.hook.text;
import cg.cli.hook.childproc;
import cg.cli.hook.edit;
import cg.cli.hook.symbol;
import cg.cli.hook.digest;
import cg.cli.hook.locate;
import cg.cli.hook.impact;
import cg.cli.hook.changes;
import cg.cli.hook.refs;
import cg.cli.hook.posttool.fast;

namespace
{
    /**
     * @brief 让 std::format 一族在本单元的第一次实例化落在这段常量的初始化上。
     *
     * @internal clang 23.1.5 配 libc++ 时，本单元去掉这段常量，前端就在实例化
     *           std::format 一族的格式串检查模板（basic_format_string 的
     *           构造函数与 __handles_）时访问违例：崩在函数体里第一次调用
     *           std::format 的位置，发布配置下重编两次结果相同；带上这段常量
     *           就通过。哪些单元会触发，规律没有查清，这里只记实测到的事实。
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
        namespace json = cg::util::json;

        /** @brief 注入上下文的字节预算（PostToolUse 与 SessionStart 各一档）。
         */
        inline constexpr std::size_t POST_TOOL_CONTEXT_BUDGET = 1200;

        /** @brief PostToolUse 事件解析产物（事件门全部通过才有效）。 */
        struct PtuEvent
        {
            std::string                 file;
            std::string                 tool_name;
            bool                        project_file = false;
            std::optional<LayoutChoice> choice;
            EditInfo                    edit;
        };

        /**
         * @brief 读一次搜索后钩子的标准输入并解析成文档。
         *
         * @internal 处理器只读一次标准输入：先按文档判要不要走记录分支（搜
         *           索类工具跑完之后补送晚到的正则结果），不走才交给编辑流
         *           程的事件解析。非管道、读不到或解析失败按空，处理器静默
         *           退出 0。
         */
        [[nodiscard]]
        auto ptu_read_event() -> std::optional<json::Document>
        {
            if (!cg::util::platform::stdin_is_piped())
            {
                return std::nullopt;
            }
            const std::string input(
                std::istreambuf_iterator<char>{std::cin},
                {});
            try
            {
                return json::Document::parse(input);
            }
            catch (const std::exception&)
            {
                return std::nullopt;
            }
        }

        /**
         * @brief 过工具白名单与文件放行，从已解析的事件文档里解析编辑信息。
         *
         * @internal 每个拒绝路径都返回空——处理器静默退出 0。语料文件
         *           与项目文件都放行：前者走符号影响面注入，后者只入队触
         *           发重采集联动——项目文件的编辑改的是语料来源（TU 清
         *           单/包含路径），不在库里产生任何符号；其余一切（配置、
         *           文档、脚本、锁文件）照旧静默。
         */
        [[nodiscard]]
        auto ptu_parse_event(const Invocation& inv, const json::Document& doc)
            -> std::optional<PtuEvent>
        {
            const auto root = doc.root();
            const auto tool = root.get("tool_name");
            if (!tool.has_value() || !tool->is_string())
            {
                return std::nullopt;
            }
            const auto tool_name = tool->as_string();
            // 工具名白名单与搜索后条目匹配器里的编辑工具那一段镜像（四种
            // 搜索工具走记录分支，进不了这里）。Update 载荷同为 file_path。
            // 比较经 ASCII 大小写折叠：宿主的小写原生名（MiniMax Code 的
            // edit/write）与 Claude Code 拼法同享分发。
            const bool edit_family =
                tool_name.has_value()
                && (cg::util::ascii_iequals(*tool_name, "Edit")
                    || cg::util::ascii_iequals(*tool_name, "Write")
                    || cg::util::ascii_iequals(*tool_name, "MultiEdit")
                    || cg::util::ascii_iequals(*tool_name, "Update"));
            if (!edit_family)
            {
                return std::nullopt;
            }
            const auto tool_input = root.get("tool_input");
            if (!tool_input.has_value() || !tool_input->is_object())
            {
                return std::nullopt;
            }
            const auto file_member = tool_input->get("file_path");
            if (!file_member.has_value() || !file_member->is_string())
            {
                return std::nullopt;
            }
            const auto file_value = file_member->as_string();
            if (!file_value.has_value() || file_value->empty()
                || file_value->find('"') != std::string_view::npos
                || (!is_corpus_file(*file_value)
                    && !cg::util::is_project_file(*file_value)))
            {
                return std::nullopt;
            }
            PtuEvent out;
            out.file = std::string{*file_value};
            // 项目文件（.sln/.vcxproj/.props/...）：编辑改的是语料来源，
            // 不产生符号——影响面查询全部跳过，注入只报联动事实。
            out.project_file = cg::util::is_project_file(out.file);
            out.choice = hook_resolved_db(inv);
            if (!out.choice.has_value())
            {
                return std::nullopt;
            }
            out.tool_name = *tool_name;
            const auto tool_response = root.get("tool_response");
            out.edit = extract_edit_info(
                *tool_input,
                tool_response,
                out.file,
                out.tool_name);
            return out;
        }

        /** @brief 编辑折入库一轮的全部会话态（快速标脏命中则整轮不存在）。 */
        struct PtuSession
        {
            HookQueryDb                qdb;
            std::optional<std::string> digest;
            PtPreLocate                pre;
            std::string                stale_note;
            std::string                refresh_state;
            bool                       update_queued = false;
            bool                       update_background = false;
            bool                       update_started = true;
            bool                       update_fallback_queued = false;
        };

        /**
         * @brief 编辑折入库：快速标脏、进程内查询会话、积压汇报、纯注释
         *        预定位与 update 派生。
         *
         * @internal 快速标脏命中（活租约在场就只入队、往钩子库写一条记录，
         *           立即收工；探测失败宁可诚实标脏也不赌一次长 update）返回
         *           空——处理器静默退出 0。本次处理器的全部查询共用一条进程
         *           内会话；update 子进程保持独立形态（写锁隔离 + 超时撒手）。
         */
        [[nodiscard]]
        auto ptu_fold_edit_into_library(
            const Invocation& inv,
            const PtuEvent&   ev) -> std::optional<PtuSession>
        {
            const std::string norm = normalize_hook_path(ev.file);
            if (pt_fast_dirty(
                    ev.choice->db,
                    ev.file,
                    norm,
                    ev.edit.span,
                    *ev.choice,
                    ev.project_file))
            {
                return std::nullopt;
            }
            const std::vector<std::string> db_args{
                "-o",
                ev.choice->root,
                "--config",
                ev.choice->config};
            PtuSession s;
            s.qdb = open_hook_query_db(ev.choice->db);
            // 无活租约：机会式汇报积压——批次刚结束而会话仍在工具循环时，
            // 下一次编辑即可看到结论，不必等用户输入。它与本次编辑的常规
            // 影响面行合并进同一个 1200B 信封（积压上限 900B）。
            s.digest = hook_digest_flush(
                *ev.choice,
                FlushMode::Opportunistic,
                DIGEST_PTU_BUDGET,
                &s.qdb);
            // 纯注释编辑不动符号契约：趁 update 尚未占用数据库先完成预定位
            // 与影响面/所属类型/族视图的预计算，detach 分支免查询。
            if (!ev.project_file)
            {
                s.pre = pt_prelocate(s.qdb, ev.file, ev.edit);
            }
            const PtUpdate upd = pt_run_update(inv, ev.file, db_args);
            s.stale_note = std::move(upd.stale_note);
            s.refresh_state = std::move(upd.refresh_state);
            s.update_queued = upd.queued;
            s.update_background = upd.background;
            s.update_started = upd.started;
            s.update_fallback_queued = upd.fallback_queued;
            return s;
        }

        /** @brief 注入发送状态（排队后缀与积压摘要拼装所需）。 */
        struct PtuEmitState
        {
            bool                       update_started = false;
            bool                       update_queued = false;
            bool                       update_background = false;
            bool                       project_file = false;
            const LayoutChoice*        choice = nullptr;
            std::optional<std::string> digest;
        };

        /**
         * @brief 发送 PostToolUse 注入：常规行裁剪到预算，积压摘要随后拼进
         *        同一信封，整体有界。
         *
         * @internal 排队状态是校验事实，不是影响面数据；压到行尾，避免挤
         *           占开头最需要被读到的符号与计数。先认领、后发送、再删
         *           除：到这里注入已写出，已认领的记录才可以删掉。发送前
         *           崩溃只会丢一轮，绝不重复。choice 只在带积压摘要时用到
         *           （摘要只能从这次编辑定位到的库里认领来）。
         */
        void ptu_emit_context_line(const PtuEmitState& st, std::string text)
        {
            if (st.update_started && st.update_queued && !st.update_background
                && !st.project_file)
            {
                text =
                    std::format("{}；影响面基于编辑前索引（更新排队）", text);
            }
            const std::size_t digest_len =
                st.digest.has_value() ? st.digest->size() : 0;
            const std::size_t normal_max =
                POST_TOOL_CONTEXT_BUDGET > digest_len + (st.digest ? 1 : 0)
                    ? POST_TOOL_CONTEXT_BUDGET - digest_len
                          - (st.digest ? 1 : 0)
                    : 0;
            std::string context = clip_injection(text, normal_max);
            if (st.digest.has_value())
            {
                context = std::format("{}\n", context);
                context += *st.digest;
            }
            if (context.size() > POST_TOOL_CONTEXT_BUDGET)
            {
                context = clip_at_most(context, POST_TOOL_CONTEXT_BUDGET);
            }
            emit_hook_context("PostToolUse", context);
            if (st.digest.has_value())
            {
                digest_flush_done(*st.choice);
            }
        }

        /**
         * @brief 项目文件分支的注入文案：按联动结论区分。
         *
         * @internal 符号定位/影响面/同文件引用对项目文件全部无意义（它们
         *           不在库里、没有符号），注入只报联动事实。文案按联动结
         *           论区分：captured（语料已刷新）、busy（重采集被互斥/未
         *           启动/超时让行，本事件留队列）、failed（采集失败，库保
         *           持上次完整语料）、untracked（无注册表联动，按未跟踪出
         *           队）、以及超时 detach（refresh_state 为空但 update 仍
         *           在后台跑）。
         */
        void ptu_apply_project_file_note(
            std::string&      line,
            const PtuEvent&   ev,
            const PtuSession& s)
        {
            if (!s.update_started)
            {
                // update 派生失败：上方通用失败文案已构造（含兜底入队
                // 状态），再点明这是项目文件、刷新未发生。
                line += "；项目文件（工程重采集未能启动，语料未刷新）";
            }
            else if (s.refresh_state == "captured")
            {
                line = std::format(
                    "[ccg] {}（项目文件；工程已重采集，新 TU/移除 TU 已"
                    "随增量索引入库）",
                    clip_tail(display_path(ev.file), 72));
            }
            else if (s.refresh_state == "failed")
            {
                line = std::format(
                    "[ccg] {}（项目文件；工程重采集失败，库保持上次完整"
                    "语料，下次编辑自动重试）",
                    clip_tail(display_path(ev.file), 72));
            }
            else if (s.refresh_state == "busy")
            {
                line = std::format(
                    "[ccg] 已记录 {}（项目文件；另一采集正在进行，本事件"
                    "已入队待收敛）",
                    clip_tail(display_path(ev.file), 72));
            }
            else if (s.refresh_state == "untracked")
            {
                line = std::format(
                    "[ccg] {}（项目文件；本库无 msbuild 注册表，按未跟踪"
                    "处理——如需联动请先 `ccg msbuild <solution>`）",
                    clip_tail(display_path(ev.file), 72));
            }
            else
            {
                // 超时 detach（或占位轮）：重采集在后台继续。
                line = std::format(
                    "[ccg] 已记录 {}（项目文件；工程重采集与增量索引在"
                    "后台进行）",
                    clip_tail(display_path(ev.file), 72));
            }
        }

        /** @brief 文件级 changes 直连查询的懒缓存（首次需要才查一次）。 */
        struct PtuChangesLazy
        {
            std::optional<HookChanges> result;
            bool                       tried = false;
        };

        /**
         * @brief 文件级 changes 的懒查询。
         *
         * @internal 截止/后台写者优先时放弃并记空（返回空 optional），后续
         *           再取直接拿到同一空结论。
         */
        [[nodiscard]]
        auto ptu_fetch_changes(
            PtuChangesLazy&    lazy,
            HookQueryDb&       qdb,
            const std::string& file,
            bool update_background) -> const std::optional<HookChanges>&
        {
            if (!lazy.tried)
            {
                lazy.tried = true;
                if (update_background
                    || hook_deadline_reached(HOOK_CHANGES_TIMEOUT))
                {
                    return lazy.result; // 截止/后台写者优先：放弃回退
                }
                lazy.result = hook_changes(qdb, file);
            }
            return lazy.result;
        }

        /** @brief 符号级注入各段共享的输入面（引用绑定，由总装保证生存期）。 */
        struct PtuSymbolCtx
        {
            HookQueryDb&                     qdb;
            const FileSymbol&                symbol;
            const EditInfo&                  edit;
            const std::string&               file;
            const std::vector<FileSymbol>&   same_line;
            std::string&                     line;
            const std::optional<FileSymbol>& pre_symbol;
            const std::optional<ImpactInfo>& pre_impact;
            const std::optional<ImpactInfo>& pre_merged_impact;
            const std::optional<ImpactInfo>& pre_owner_impact;
            bool                             field_like;
            bool                             method_like;
            bool                             update_queued;
        };

        /**
         * @brief 符号注入的公共收尾：引用段、owner 代理与发送。
         *
         * @internal 缺位与零消费者两形态的行装配都以同一组尾段结束
         *           （引用清单 → owner 代理 → 发送）。
         */
        void ptu_finish_symbol_line(
            const PtuSymbolCtx& ctx,
            const PtuEmitState& emit_state,
            const PtSymbolRefs& srefs,
            const std::string&  source_file)
        {
            append_pt_symbol_refs(
                ctx.line,
                srefs.refs,
                srefs.same_name_owners,
                ctx.symbol,
                ctx.field_like,
                ctx.method_like);
            append_pt_owner_proxy(
                ctx.line,
                ctx.qdb,
                ctx.symbol,
                source_file,
                ctx.pre_owner_impact,
                ctx.pre_symbol,
                ctx.field_like);
            ptu_emit_context_line(emit_state, std::move(ctx.line));
        }

        /**
         * @brief 影响面查询缺位（未查询/失败两种）的符号注入。
         */
        void ptu_emit_impact_unavailable(
            const PtuSymbolCtx& ctx,
            const PtuEmitState& emit_state,
            const ImpactInfo&   impact,
            const PtSymbolRefs& srefs,
            const std::string&  source_file)
        {
            if (!impact.attempted)
            {
                // 没查询与查询失败是两件事：预算/背景更新让它没
                // 发生，就不能写成"无法精确解析"。
                ctx.line = std::format(
                    "{}；影响面未查询（索引更新占用，已跳过）",
                    ctx.line);
                ptu_finish_symbol_line(ctx, emit_state, srefs, source_file);
                return;
            }
            // 同名重载/名字歧义时 impact 绑定不到 uid。文件级
            // `changes` 报出的可能是整文件数百个消费者（B#1 的
            // 498），那不是这个符号的消费者；宁可不给大数。
            ctx.line = std::format("{}；符号级影响无法精确解析", ctx.line);
            if (!impact.reason.empty())
            {
                ctx.line += std::format("（{}）", impact.reason);
            }
            ctx.line = std::format(
                "{}；已省略文件级消费者（文件级计数不代表该"
                "符号）",
                ctx.line);
            ptu_finish_symbol_line(ctx, emit_state, srefs, source_file);
        }

        /**
         * @brief 直接消费者为 0 的符号注入：按符号形态给未建模边界说明。
         */
        void ptu_emit_impact_zero(
            const PtuSymbolCtx& ctx,
            const PtuEmitState& emit_state,
            const ImpactInfo&   impact,
            const PtSymbolRefs& srefs,
            const std::string&  source_file)
        {
            // 数字与边界说明各只出现一次：字段的“0”必须紧跟未建模
            // 说明，否则会被读成“该字段无人使用”；其余类型同理，
            // 不先写一个孤立的“直接 0，传递 0”再补一句解释。
            if (srefs.test_like)
            {
                // gtest 用例由测试框架注册，图内 0 外部消费者是
                // 构造使然；如实说明，避免读者把它当成遗漏。
                ctx.line = std::format(
                    "{}；上游消费者 0（直接 0）；该符号是 gtest "
                    "测试用例（仅由测试框架注册，图内无外部消费"
                    "者属预期）",
                    ctx.line);
            }
            else if (ctx.field_like)
            {
                // 图只记录 calls 与类型 uses；字段/变量的读写没有
                // 边。这里如实说明未建模，而不是断言“无消费者”。
                ctx.line = std::format(
                    "{}；上游消费者 0（直接 0；图未建模字段读取，"
                    "uses 只指向类型声明，不能据此断言无消费者）",
                    ctx.line);
            }
            else if (ctx.method_like)
            {
                // 接口方法、虚函数与导出符号的调用者常在图外；
                // 只能陈述“图内无调用边”，不能断言无人调用。
                ctx.line = std::format(
                    "{}；上游消费者 0（直接 0；图内无调用边，虚派"
                    "发、取址与接口/导出消费者未建模，不能据此"
                    "断言无消费者）",
                    ctx.line);
            }
            else if (ctx.symbol.kind == "enum")
            {
                // uses 边只接纳 record/struct/union（游标门面 cg.clang 的
                // is_record_kind），枚举的入边恒为 0；不能写成
                // “uses 已计入”来断言无使用。
                ctx.line = std::format(
                    "{}；上游消费者 0（直接 0；图未建模枚举作为"
                    "类型的 uses，uses 只指向 record，不能据此断"
                    "言无使用）",
                    ctx.line);
            }
            else if (cg::db::is_type_like(ctx.symbol.kind))
            {
                ctx.line = std::format(
                    "{}；上游消费者 0（直接 0；类型 uses 已计入，"
                    "模板实例化/文本引用未建模）",
                    ctx.line);
            }
            else
            {
                ctx.line = std::format(
                    "{}；上游消费者 0（直接 0；同文件 CALLS 已计"
                    "入，取址/字段访问未建模）",
                    ctx.line);
            }
            bool refs_have_call = false;
            for (const TextReference& ref : srefs.refs)
            {
                if (ref.nature == ReferenceNature::Call)
                {
                    refs_have_call = true;
                    break;
                }
            }
            if (ctx.method_like && refs_have_call)
            {
                // 调用点就在同文件，但图里没有到本符号的边：这是
                // 接口/虚派发解析边界，不是“无人调用”。
                ctx.line = std::format(
                    "{}；文本调用点未解析到本符号（接口/虚派发）"
                    "，图内 0 不代表无人调用",
                    ctx.line);
            }
            if (ctx.method_like && ctx.edit.comment_only)
            {
                // 纯注释编辑默认用 --no-merge；虚方法/接口实现的
                // 消费者经基类派发，自身直接边为 0。用预定位阶段
                // 算好的族视图，使 detach
                // 后也能看到“接口契约消费者”。
                std::optional<ImpactInfo> merged = ctx.pre_merged_impact;
                if (!merged.has_value()
                    && !hook_deadline_reached(HOOK_IMPACT_TIMEOUT))
                {
                    merged = symbol_impact(ctx.qdb, ctx.symbol, true);
                }
                if (merged.has_value() && merged->ok && merged->direct > 0)
                {
                    ctx.line += std::format(
                        "；虚函数族/接口派发视角直接消费者 {}（经基类"
                        "派发；本符号自身直接 0）",
                        merged->direct);
                    append_consumers(
                        ctx.line,
                        merged->direct_symbols,
                        source_file,
                        5,
                        "；族消费者: ");
                }
            }
            ptu_finish_symbol_line(ctx, emit_state, srefs, source_file);
        }

        /**
         * @brief 常规影响面注入：消费者计数、直接风险与截断标注。
         */
        void ptu_emit_impact_report(
            const PtuSymbolCtx& ctx,
            const PtuEmitState& emit_state,
            const ImpactInfo&   impact,
            std::int64_t        self_direct)
        {
            // 深度 3 被截断时 impacted/transitive 只是下界，不能
            // 写成精确计数。虚函数族合并必须标注：合并后的 direct
            // 不是本符号自身的直接消费者数。
            std::string family_note;
            if (impact.family_size > 1)
            {
                family_note =
                    std::format("，含虚函数家族 {} 个实现", impact.family_size);
                if (self_direct == 0)
                {
                    family_note =
                        std::format("{}；本符号自身直接 0", family_note);
                }
                else if (self_direct > 0)
                {
                    family_note +=
                        std::format("；本符号自身直接 {}", self_direct);
                }
            }
            ctx.line += std::format(
                "；上游消费者 {}{}（直接 {}{}，传递 {}）",
                impact.truncated ? "≥" : "",
                impact.impacted,
                impact.direct,
                family_note,
                impact.transitive);
            ctx.line += std::format(
                "，直接风险 {}",
                direct_risk_name(impact.direct, impact.fan_in));
            if (impact.truncated)
            {
                ctx.line = std::format("{}（深度 3 内）", ctx.line);
            }
            if (impact.dispatch_stale > 0)
            {
                ctx.line += std::format(
                    "；派发分析滞后 {} 文件（虚调用计数含旧数据，ccg "
                    "update --drain 收敛）",
                    impact.dispatch_stale);
            }
            append_consumers(ctx.line, impact.direct_symbols, ctx.file, 5);
            if (impact.direct > 5)
            {
                ctx.line += std::format(" 等 {} 项", impact.direct);
            }
            ptu_emit_context_line(emit_state, std::move(ctx.line));
        }

        /**
         * @brief 符号级主路径：报告被编辑符号自己的上游影响面。
         *
         * @internal 纯注释编辑另有标注（符号契约未变）。行号按盘上文本校
         *           正后才进引用收集（collect_pt_refs）；影响面预计算结果
         *           优先，截止余量内现查兜底。
         */
        void ptu_report_symbol(
            const PtuSymbolCtx& ctx,
            const PtuEmitState& emit_state)
        {
            ImpactInfo impact;
            if (ctx.pre_impact.has_value() && ctx.pre_symbol.has_value()
                && ctx.pre_symbol->uid == ctx.symbol.uid)
            {
                impact = ctx.pre_impact.value();
            }
            else if (!hook_deadline_reached(HOOK_IMPACT_TIMEOUT))
            {
                impact = symbol_impact(
                    ctx.qdb,
                    ctx.symbol,
                    /*merge_family=*/!ctx.edit.comment_only);
            }
            // 非注释编辑保留族合并视图（契约改动确实波及族内实现），
            // 但另取一次 no-merge 计数，避免把族合计写成自身直接消费者。
            std::int64_t self_direct = -1;
            if (!ctx.edit.comment_only && impact.ok && impact.family_size > 1
                && !hook_deadline_reached(HOOK_IMPACT_TIMEOUT))
            {
                if (const ImpactInfo own =
                        symbol_impact(ctx.qdb, ctx.symbol, false);
                    own.ok)
                {
                    self_direct = own.direct;
                }
            }
            const std::string shown_file =
                ctx.symbol.file.empty() ? ctx.file : ctx.symbol.file;
            // 库内行号可能滞后于本次编辑；盘上声明行更可信。纯注释编辑
            // 会让声明整体下移，即使更新已执行也要按磁盘校正，否则注入
            // 会展示旧行号并把自己的声明当成引用。
            std::int64_t shown_line = ctx.symbol.line;
            if ((ctx.update_queued || ctx.edit.comment_only)
                && ctx.symbol.line > 0)
            {
                if (const auto text = read_text_file(shown_file);
                    text.has_value())
                {
                    const std::string_view name =
                        ctx.symbol.name.empty()
                            ? std::string_view{ctx.symbol.qualified_name}
                            : std::string_view{ctx.symbol.name};
                    const std::size_t window =
                        3 + (ctx.edit.span.have_line ? ctx.edit.span.lines : 0);
                    if (const std::size_t actual = declaration_line_near(
                            *text,
                            name,
                            ctx.symbol.kind,
                            static_cast<std::size_t>(ctx.symbol.line),
                            window);
                        actual != 0)
                    {
                        shown_line = static_cast<std::int64_t>(actual);
                    }
                }
            }
            ctx.line += std::format(
                "；被编辑符号 {}（{}，{}:{}）",
                clip_display_symbol(ctx.symbol.qualified_name, 80),
                ctx.symbol.kind,
                clip(basename_of(shown_file), 40),
                shown_line);
            if (!ctx.same_line.empty())
            {
                ctx.line = std::format("{}；同线符号: ", ctx.line);
                std::size_t extra = 0;
                for (const FileSymbol& sibling : ctx.same_line)
                {
                    if (extra != 0)
                    {
                        ctx.line += "、";
                    }
                    ctx.line += clip(
                        sibling.name.empty() ? sibling.qualified_name
                                             : sibling.name,
                        40);
                    ctx.line += std::format("（{}）", sibling.kind);
                    if (++extra >= 5)
                    {
                        break;
                    }
                }
                if (ctx.same_line.size() > extra)
                {
                    ctx.line += std::format(" 等 {} 个", ctx.same_line.size());
                }
            }
            if (ctx.edit.comment_only)
            {
                // 只在此处说一次：注释/空白编辑不动契约，风险也不变。
                ctx.line = std::format(
                    "{}；仅注释/空白改动（符号契约不变，风险: 不变）",
                    ctx.line);
            }
            const std::string source_file =
                ctx.symbol.file.empty() ? ctx.file : ctx.symbol.file;
            const std::string_view symbol_name =
                ctx.symbol.name.empty()
                    ? std::string_view{ctx.symbol.qualified_name}
                    : std::string_view{ctx.symbol.name};
            // 同文件文本证据（引用行/同名多归属/gtest 判定）整体在
            // collect_pt_refs 收集。
            const PtSymbolRefs srefs = collect_pt_refs(
                ctx.qdb,
                ctx.symbol,
                ctx.edit,
                shown_line,
                source_file,
                symbol_name,
                ctx.field_like,
                ctx.method_like,
                ctx.update_queued);
            if (!impact.ok)
            {
                ptu_emit_impact_unavailable(
                    ctx,
                    emit_state,
                    impact,
                    srefs,
                    source_file);
                return;
            }
            if (impact.direct == 0)
            {
                ptu_emit_impact_zero(
                    ctx,
                    emit_state,
                    impact,
                    srefs,
                    source_file);
                return;
            }
            if (ctx.edit.comment_only)
            {
                // 注释/空白编辑不动契约：传递扇出对本次编辑没有行动
                // 价值，只报直接消费者，也不带截断提示。
                ctx.line += std::format("；直接消费者 {}", impact.direct);
                append_consumers(ctx.line, impact.direct_symbols, ctx.file, 5);
                if (impact.direct > 5)
                {
                    ctx.line += std::format(" 等 {} 项", impact.direct);
                }
                ptu_emit_context_line(emit_state, std::move(ctx.line));
                return;
            }
            ptu_emit_impact_report(ctx, emit_state, impact, self_direct);
        }

        /**
         * @brief 文件级回退：未能定位符号或符号级计数不可用时的
         *        changes --depth 1 注入。
         *
         * @internal 深度 1 只取直接消费者——传递扇出正是旧文本噪音的主因。
         */
        void ptu_fallback_file_report(
            const PtuEmitState&              emit_state,
            std::string&                     line,
            PtuChangesLazy&                  changes_lazy,
            HookQueryDb&                     qdb,
            const std::string&               file,
            const std::optional<FileSymbol>& symbol)
        {
            const std::optional<HookChanges>& changes = ptu_fetch_changes(
                changes_lazy,
                qdb,
                file,
                emit_state.update_background);
            if (!changes.has_value())
            {
                // 回退查询失败（后台写者/截止）时仍要说话：更新本身已经
                // 给出可核查的事实（已入库 / 排队 / 后台继续），吞掉它
                // 只会让读者把 hook 失效与“无影响面”混为一谈。符号定位
                // 成功时 line 里已带符号；失败时至少保留首行状态。
                ptu_emit_context_line(emit_state, std::move(line));
                return;
            }
            if (!changes->any_known)
            {
                // 新建/未跟踪文件此前完全静默；一行说明比“无输出”更有用，
                // 也避免读者把缺失当成 hook 失效。
                line = std::format(
                    "{}；本文件未被索引（新建或不在 compile_commands），"
                    "暂无影响面",
                    line);
                ptu_emit_context_line(emit_state, std::move(line));
                return;
            }
            if (!symbol.has_value())
            {
                line = std::format("{}；未能从本次编辑定位符号", line);
            }
            const std::int64_t count =
                static_cast<std::int64_t>(changes->consumers.size());
            if (count == 0)
            {
                line += "；文件级直接消费者 0（可能仅测试内部/未解析调用；"
                        "同文件调用者见 depth 1）";
            }
            else
            {
                line += std::format("；文件级直接消费者 {}（depth 1）", count);
                line = std::format("{}；最相关: ", line);
                std::size_t shown = 0;
                for (std::size_t i = 0;
                     i < changes->consumers.size() && shown < 3;
                     ++i)
                {
                    const HookChanges::Consumer& consumer =
                        changes->consumers[i];
                    if (consumer.qualified_name.empty())
                    {
                        continue;
                    }
                    if (shown != 0)
                    {
                        line += "、";
                    }
                    line += clip_display_symbol(consumer.qualified_name, 60);
                    // 旧 JSON 的 file/line 与 qualified_name 同条件在场（行
                    // 物化成功即三字段齐写），此处非空名字即同此条件。
                    line += std::format(
                        "（定义于 {}:{}）",
                        clip(basename_of(consumer.file), 32),
                        consumer.line);
                    ++shown;
                }
                if (count > 3)
                {
                    line += std::format(" 等 {} 项", count);
                }
            }
            ptu_emit_context_line(emit_state, std::move(line));
        }

        /**
         * @brief PostToolUse 处理器：刷新被编辑文件的库，再把该文件的影响面
         *        浓缩为一行有界上下文。
         *
         * 每个跳过与失败路径都静默（零输出、退出 0）——钩子绝不可使它观察的
         * 工具调用失败。
         *
         * @internal
         * 手工控制台运行时绝不吊在 stdin 上；此处尚无索引时不作声（技能里
         * 教了 `ccg index`）。第一步把编辑折入库：`ccg update` 经库协调队列
         * 入队并小批排空；活持有者在场时这是一次仍把文件留在队列里的空操作。
         * 第二步从 tool_input/tool_response 还原编辑落点（structuredPatch 的
         * 新增行优先），在落点附近按标识符 token 查到被编辑符号，再经
         * `ccg impact --direction up` 报它自己的上游影响面（直接层优先）。
         * 只有定位失败或同名重载无法唯一解析时，才退回文件级 `ccg changes
         * --depth 1`——整文件种子集与传递扇出正是旧文本 CRITICAL 噪音的主因。
         * 纯注释/空白编辑会显式标注“符号契约未变”。未被本库跟踪的文件无言
         * 可发。
         *
         * 搜索类工具（Grep、Bash、PowerShell、Search）跑完之后也走这里（成
         * 功与失败两个事件）：它们的负载没有编辑，只去钩子库看一眼有没有晚
         * 到的正则结果，有就认领、注入，没有就直接返回，不捎带摘要。
         */
        auto hook_posttooluse(const Invocation& inv) -> int
        {
            try
            {
                const auto doc = ptu_read_event();
                if (!doc.has_value())
                {
                    return 0;
                }
                const auto root = doc->root();
                const auto branch = lookup::record_branch_of(root);
                if (branch != lookup::RecordBranch::none)
                {
                    const std::string key = member_string(root, "tool_use_id");
                    if (key.empty())
                    {
                        return 0;
                    }
                    const auto choice = hook_resolved_db(inv);
                    if (choice.has_value())
                    {
                        lookup::deliver(
                            *choice,
                            key,
                            lookup::envelope_event_of(branch),
                            lookup::worker_budget() - PTU_QUERY_MARGIN,
                            hook_remaining_budget(),
                            emit_hook_context);
                    }
                    return 0;
                }
                const std::optional<PtuEvent> ev = ptu_parse_event(inv, *doc);
                if (!ev.has_value())
                {
                    return 0;
                }
                std::optional<PtuSession> session =
                    ptu_fold_edit_into_library(inv, *ev);
                if (!session.has_value())
                {
                    return 0;
                }

                std::string line;
                if (!session->update_started)
                {
                    // 诚实提示：更新没有启动，绝不写“已入库”。入队兜底成功时
                    // 说明下一次刷新会补上，失败时连这句也不承诺。
                    line = std::format(
                        "[ccg] {} 未能启动索引更新{}（影响面基于编辑前索引）",
                        clip_tail(display_path(ev->file), 72),
                        session->update_fallback_queued ? "，已入队待下次刷新"
                                                        : "");
                }
                else if (session->update_background)
                {
                    // 只有预定位阶段真的算过影响面，才能说“基于既有索引”；
                    // 预算连预计算都没留下时如实写“未查询”，避免暗示下面
                    // 会有一份省略了的影响面。
                    line = std::format(
                        "[ccg] 已记录 {}（索引更新在后台继续；{}）",
                        clip_tail(display_path(ev->file), 72),
                        (session->pre.impact.has_value()
                         && session->pre.impact->attempted)
                            ? "影响面基于既有索引"
                            : "影响面未查询（索引更新占用，已跳过）");
                }
                else
                {
                    line = std::format(
                        "[ccg] {} {}",
                        session->update_queued ? "已记录" : "已入库",
                        clip_tail(display_path(ev->file), 72));
                }
                if (!session->stale_note.empty())
                {
                    line += std::format("（{}）", session->stale_note);
                }
                PtuEmitState emit_state{
                    .update_started = session->update_started,
                    .update_queued = session->update_queued,
                    .update_background = session->update_background,
                    .project_file = ev->project_file,
                    .choice = &*ev->choice,
                    .digest = std::move(session->digest)};

                if (ev->project_file)
                {
                    ptu_apply_project_file_note(line, *ev, *session);
                    ptu_emit_context_line(emit_state, std::move(line));
                    return 0;
                }

                // `ccg changes` 的进程内直连（懒加载）一次取两样东西：库内规范
                // 路径（`query --file` 的路径过滤是大小写敏感的，而 Claude Code
                // 传来的 file_path 可能是模型自行拼的小写形态）和文件级回退所
                // 需的消费者——主路径失败或走到回退时才真正需要。
                PtuChangesLazy                   changes_lazy;
                const std::optional<FileSymbol>& pre_symbol =
                    session->pre.symbol;
                const std::vector<FileSymbol>& pre_same_line =
                    session->pre.same_line;
                // 符号级主路径：报告被编辑符号自己的上游影响面，而不是整文件
                // 全部符号的扇出。纯注释编辑另有标注（符号契约未变）。
                std::vector<FileSymbol>   same_line;
                std::optional<FileSymbol> symbol;
                if (pre_symbol.has_value())
                {
                    // 纯注释编辑的符号契约未变：update 前定位到的符号就是答案，
                    // 不再重复查询。这同时覆盖 detach 分支（后台写者会让新查询
                    // 阻塞）与“update 用满预算、截止余量已不够再查询”的分支。
                    symbol = pre_symbol;
                    same_line = pre_same_line;
                }
                else
                {
                    symbol = locate_edited_symbol(
                        session->qdb,
                        ev->file,
                        ev->edit,
                        &same_line);
                }
                if (!symbol.has_value() && !session->update_background)
                {
                    const std::optional<HookChanges>& changes =
                        ptu_fetch_changes(
                            changes_lazy,
                            session->qdb,
                            ev->file,
                            session->update_background);
                    if (changes.has_value() && !changes->canonical.empty()
                        && basename_of(changes->canonical)
                               != basename_of(ev->file))
                    {
                        same_line.clear();
                        symbol = locate_edited_symbol(
                            session->qdb,
                            changes->canonical,
                            ev->edit,
                            &same_line);
                    }
                }
                if (symbol.has_value())
                {
                    const bool field_like = cg::db::is_value_like(symbol->kind);
                    const bool method_like =
                        cg::db::is_method_like(symbol->kind);
                    PtuSymbolCtx ctx{
                        .qdb = session->qdb,
                        .symbol = *symbol,
                        .edit = ev->edit,
                        .file = ev->file,
                        .same_line = same_line,
                        .line = line,
                        .pre_symbol = pre_symbol,
                        .pre_impact = session->pre.impact,
                        .pre_merged_impact = session->pre.merged_impact,
                        .pre_owner_impact = session->pre.owner_impact,
                        .field_like = field_like,
                        .method_like = method_like,
                        .update_queued = session->update_queued};
                    ptu_report_symbol(ctx, emit_state);
                    return 0;
                }

                ptu_fallback_file_report(
                    emit_state,
                    line,
                    changes_lazy,
                    session->qdb,
                    ev->file,
                    symbol);
                return 0;
            }
            catch (const std::exception&)
            {
                return 0;
            }
        }

        /**
         * @brief UserPromptSubmit 处理器：用户下一次输入前汇报积压的批次结论。
         *
         * @internal
         * 官方契约：该事件支持 `hookSpecificOutput.additionalContext`，且 exit
         * 0 的纯文本 stdout 也会进上下文——因此静默路径必须零 stdout，诊断只走
         * stderr。批次仍在跑时 handler 毫秒级返回（需求 5）。
         */
        auto hook_userpromptsubmit(const Invocation& inv) -> int
        {
            try
            {
                // 手工控制台运行时绝不能吊在 stdin 上；宿主的 UserPromptSubmit
                // 输入与本 hook 无关，但必须读空管道，避免宿主写端阻塞。
                if (!cg::util::platform::stdin_is_piped())
                {
                    return 0;
                }
                const std::string input(
                    std::istreambuf_iterator<char>{std::cin},
                    {});
                (void)input;
                const auto choice = hook_resolved_db(inv);
                if (!choice.has_value())
                {
                    return 0;
                }
                const auto digest =
                    hook_digest_flush(*choice, FlushMode::Poll, DIGEST_BUDGET);
                if (!digest.has_value() || digest->empty())
                {
                    // 收敛时机：用户下一次输入前，若快速批留下了未收敛的
                    // 派发滞后（队列已空、无活租约），后台派生一次 --drain。
                    // flush 没汇报结论不代表库干净——钩子库里可以一条记录
                    // 都没有。
                    maybe_detach_dispatch_drain(*choice);
                    return 0; // 静默路径：零 stdout（exit 0
                              // 的文本也会进上下文）
                }
                // 诊断只许写 stderr：UserPromptSubmit 的 stdout 会被宿主当作
                // 上下文注入，任何调试打印都会变成垃圾。
                emit_hook_context("UserPromptSubmit", *digest);
                digest_flush_done(*choice);
                maybe_detach_dispatch_drain(*choice);
                return 0;
            }
            catch (const std::exception&)
            {
                return 0;
            }
        }
    } // namespace detail
} // namespace cg::cli
