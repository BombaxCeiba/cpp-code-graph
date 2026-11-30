/**
 * @module cg.cli.hook.settings
 *
 * @brief `ccg hook` 家族的设置文件一面：带注释的 JSON 方言的解析与保区间改写，
 *        以及受管钩子条目的规格与安装文本。
 *
 * @internal 编辑器只增删自己的条目，其余每个字节（注释、排版、邻居条目）
 *           原样保留；条目按针识别；无法解析的设置文件被拒绝、绝不覆写。
 */
export module cg.cli.hook.settings;

import std;
import cg.util;
import cg.cli.parse.model;

export namespace cg::cli
{
    namespace detail
    {
        namespace fs = std::filesystem;
        namespace json = cg::util::json;

        /**
         * @brief 一个已解析的 JSON(C) 值：记录其源区间；容器另记每个子项的
         *        区间。
         *
         * @internal
         * 编辑器对这些区间做外科手术式文本编辑；没有东西被重新序列化，故
         * 被编辑条目之外的注释、键序与排版逐字节存活。
         */
        struct SettingsNode
        {
            enum class Type : std::uint8_t
            {
                Object,
                Array,
                String,
                Literal
            };
            Type        type = Type::Literal;
            std::size_t begin = 0; // 值首字符的偏移
            std::size_t end = 0;   // 值末字符之后一格
            std::size_t after_open =
                0; // 容器：内部首位置，越过前导空白/注释（空时的安全插入点）
            std::string               text;   // 字符串：反转义后的内容
            std::vector<std::string>  keys;   // 对象
            std::vector<SettingsNode> values; // 对象
            std::vector<std::size_t>
                key_begins; // 对象：各键开引号的偏移（成员清除区间为
                            // 键始..值终）
            std::vector<SettingsNode> elements; // 数组

            [[nodiscard]]
            auto member(std::string_view key) const -> const SettingsNode*
            {
                for (std::size_t i = 0; i < keys.size(); ++i)
                {
                    if (keys[i] == key)
                    {
                        return &values[i];
                    }
                }
                return nullptr;
            }
        };

        /**
         * @brief 递归下降 JSONC 解析器。
         *
         * 支持 JSON 加行注释与块注释（斜杠斜杠、斜杠星形式）与尾逗号——用户
         * 维护的设置文件漂移成的方言。畸形输入时抛出点名偏移的
         * std::runtime_error；安装器对这种文件拒绝触碰而非写入。
         *
         * @internal
         * 字符串中的 \uXXXX 转义原样保留：此处比较的键与针都是 ASCII，解码形
         * 态永远无关紧要。
         */
        class SettingsParser
        {
        public:
            explicit SettingsParser(std::string_view text) : text_{text} {}

            /** @brief 解析整份文档；空/纯注释文件返回空。 */
            [[nodiscard]]
            auto parse_document() -> std::optional<SettingsNode>
            {
                skip_ws();
                if (pos_ >= text_.size())
                {
                    return std::nullopt;
                }
                SettingsNode root = parse_value();
                skip_ws();
                if (pos_ < text_.size())
                {
                    throw std::runtime_error{std::format(
                        "settings: trailing content at offset {}",
                        pos_)};
                }
                return root;
            }

        private:
            [[nodiscard]]
            auto error(std::string_view what) const -> std::runtime_error
            {
                return std::runtime_error{
                    std::format("settings: {} at offset {}", what, pos_)};
            }

            void skip_ws()
            {
                for (;;)
                {
                    while (pos_ < text_.size()
                           && (text_[pos_] == ' ' || text_[pos_] == '\t'
                               || text_[pos_] == '\r' || text_[pos_] == '\n'))
                    {
                        ++pos_;
                    }
                    if (pos_ + 1 < text_.size() && text_[pos_] == '/'
                        && text_[pos_ + 1] == '/')
                    {
                        pos_ += 2;
                        while (pos_ < text_.size() && text_[pos_] != '\n')
                        {
                            ++pos_;
                        }
                        continue;
                    }
                    if (pos_ + 1 < text_.size() && text_[pos_] == '/'
                        && text_[pos_ + 1] == '*')
                    {
                        pos_ += 2;
                        while (
                            pos_ + 1 < text_.size()
                            && !(text_[pos_] == '*' && text_[pos_ + 1] == '/'))
                        {
                            ++pos_;
                        }
                        pos_ = std::min(pos_ + 2, text_.size());
                        continue;
                    }
                    return;
                }
            }

            [[nodiscard]]
            auto parse_value() -> SettingsNode
            {
                if (pos_ >= text_.size())
                {
                    throw error("unexpected end of input");
                }
                switch (text_[pos_])
                {
                case '{':
                    return parse_object();
                case '[':
                    return parse_array();
                case '"':
                    return parse_string();
                default:
                    return parse_literal();
                }
            }

            [[nodiscard]]
            auto parse_string() -> SettingsNode
            {
                SettingsNode node;
                node.type = SettingsNode::Type::String;
                node.begin = pos_;
                ++pos_; // 越过起始引号（非内容字符）
                while (pos_ < text_.size())
                {
                    const char c = text_[pos_];
                    if (c == '"')
                    {
                        ++pos_;
                        node.end = pos_;
                        return node;
                    }
                    if (c == '\\' && pos_ + 1 < text_.size())
                    {
                        const char esc = text_[pos_ + 1];
                        switch (esc)
                        {
                        case 'n':
                            node.text += '\n';
                            break;
                        case 't':
                            node.text += '\t';
                            break;
                        case 'r':
                            node.text += '\r';
                            break;
                        case 'b':
                            node.text += '\b';
                            break;
                        case 'f':
                            node.text += '\f';
                            break;
                        default:
                            node.text += esc;
                            break;
                        }
                        if (esc == 'u' && pos_ + 5 < text_.size())
                        {
                            node.text.append(text_.substr(pos_ + 2, 4));
                            pos_ += 6;
                        }
                        else
                        {
                            pos_ += 2;
                        }
                        continue;
                    }
                    node.text += c;
                    ++pos_;
                }
                throw error("unterminated string");
            }

            [[nodiscard]]
            auto parse_object() -> SettingsNode
            {
                SettingsNode node;
                node.type = SettingsNode::Type::Object;
                node.begin = pos_;
                ++pos_;
                skip_ws();
                node.after_open = pos_;
                if (pos_ < text_.size() && text_[pos_] == '}')
                {
                    node.end = pos_ + 1;
                    ++pos_;
                    return node;
                }
                for (;;)
                {
                    skip_ws();
                    if (pos_ >= text_.size() || text_[pos_] != '"')
                    {
                        throw error("expected an object key");
                    }
                    const std::size_t key_begin = pos_;
                    SettingsNode      key = parse_string();
                    skip_ws();
                    if (pos_ >= text_.size() || text_[pos_] != ':')
                    {
                        throw error("expected ':' after an object key");
                    }
                    ++pos_;
                    skip_ws();
                    SettingsNode value = parse_value();
                    node.keys.push_back(std::move(key.text));
                    node.key_begins.push_back(key_begin);
                    node.values.push_back(std::move(value));
                    skip_ws();
                    if (pos_ < text_.size() && text_[pos_] == ',')
                    {
                        ++pos_;
                        skip_ws();
                        if (pos_ < text_.size() && text_[pos_] == '}')
                        {
                            break; // 容忍尾随逗号
                        }
                        continue;
                    }
                    break;
                }
                skip_ws();
                if (pos_ >= text_.size() || text_[pos_] != '}')
                {
                    throw error("expected '}' closing an object");
                }
                node.end = pos_ + 1;
                ++pos_;
                return node;
            }

            [[nodiscard]]
            auto parse_array() -> SettingsNode
            {
                SettingsNode node;
                node.type = SettingsNode::Type::Array;
                node.begin = pos_;
                ++pos_;
                skip_ws();
                node.after_open = pos_;
                if (pos_ < text_.size() && text_[pos_] == ']')
                {
                    node.end = pos_ + 1;
                    ++pos_;
                    return node;
                }
                for (;;)
                {
                    skip_ws();
                    node.elements.push_back(parse_value());
                    skip_ws();
                    if (pos_ < text_.size() && text_[pos_] == ',')
                    {
                        ++pos_;
                        skip_ws();
                        if (pos_ < text_.size() && text_[pos_] == ']')
                        {
                            break; // 容忍尾随逗号
                        }
                        continue;
                    }
                    break;
                }
                skip_ws();
                if (pos_ >= text_.size() || text_[pos_] != ']')
                {
                    throw error("expected ']' closing an array");
                }
                node.end = pos_ + 1;
                ++pos_;
                return node;
            }

            [[nodiscard]]
            auto parse_literal() -> SettingsNode
            {
                SettingsNode node;
                node.type = SettingsNode::Type::Literal;
                node.begin = pos_;
                while (pos_ < text_.size())
                {
                    const char c = text_[pos_];
                    if (c == ',' || c == '}' || c == ']' || c == ' '
                        || c == '\t' || c == '\r' || c == '\n' || c == '/')
                    {
                        break;
                    }
                    ++pos_;
                }
                if (pos_ == node.begin)
                {
                    throw error("unexpected character");
                }
                node.end = pos_;
                return node;
            }

            std::string_view text_;
            std::size_t      pos_ = 0;
        };

        /**
         * @brief 一次外科手术式文本替换；与其他已记录编辑作为一批施加，最晚
         *         偏移在前，使更早的偏移无需重解析即保持有效。
         */
        struct SettingsEdit
        {
            std::size_t begin = 0;
            std::size_t end = 0;
            std::string replacement;
        };

        /**
         * @brief settings 文本的外科手术式编辑器：记录清除与插入，一次性渲染。
         */
        class SettingsEditor
        {
        public:
            explicit SettingsEditor(std::string text) : text_{std::move(text)}
            {
            }

            /**
             * @brief 记录一个成员/元素区间的感知逗号清除。
             *
             * @internal
             * 前面的逗号胜出（它属于前一位邻居的尾部）；首子项的清除改取后面
             * 的逗号；完全没有逗号则容器变空、依旧合法。逗号周围的空白并入
             * 清除；注释不并入（用户放在被删条目旁的注释是用户内容，留下）。
             * 区间来自解析树，故待施清除要么嵌套要么不相交：已接受区间内部的
             * 清除被丢弃，包围已接受区间者先吞掉它们——施加的批次必须保持
             * 无重叠，否则后续偏移会作用在错位的文本上。残余的部分重叠意味
             * 共享此逗号的兄弟清除：退回用朴素区间顶住。
             */
            void erase(std::size_t begin, std::size_t end)
            {
                std::size_t b = begin;
                std::size_t e = end;
                std::size_t i = begin;
                while (i > 0
                       && (text_[i - 1] == ' ' || text_[i - 1] == '\t'
                           || text_[i - 1] == '\r' || text_[i - 1] == '\n'))
                {
                    --i;
                }
                if (i > 0 && text_[i - 1] == ',')
                {
                    b = i - 1;
                }
                else
                {
                    std::size_t j = end;
                    for (;;)
                    {
                        while (j < text_.size()
                               && (text_[j] == ' ' || text_[j] == '\t'
                                   || text_[j] == '\r' || text_[j] == '\n'))
                        {
                            ++j;
                        }
                        if (j + 1 < text_.size() && text_[j] == '/'
                            && (text_[j + 1] == '/' || text_[j + 1] == '*'))
                        {
                            if (text_[j + 1] == '/')
                            {
                                while (j < text_.size() && text_[j] != '\n')
                                {
                                    ++j;
                                }
                            }
                            else
                            {
                                while (
                                    j + 1 < text_.size()
                                    && !(
                                        text_[j] == '*' && text_[j + 1] == '/'))
                                {
                                    ++j;
                                }
                                j = std::min(j + 2, text_.size());
                            }
                            continue;
                        }
                        break;
                    }
                    if (j < text_.size() && text_[j] == ',')
                    {
                        e = j + 1;
                    }
                }
                for (const SettingsEdit& accepted : erases_)
                {
                    if (accepted.begin <= begin && end <= accepted.end)
                    {
                        return;
                    }
                }
                std::erase_if(
                    erases_,
                    [b, e](const SettingsEdit& a)
                    { return b <= a.begin && a.end <= e; });
                for (const SettingsEdit& accepted : erases_)
                {
                    if (b < accepted.end && accepted.begin < e)
                    {
                        b = begin;
                        e = end;
                        break;
                    }
                }
                erases_.push_back(SettingsEdit{b, e, ""});
            }

            /**
             * @brief 在 at（调用方从解析导出的逗号安全锚点）记录一次插入。
             *
             * @internal
             * first_in_container 表示锚点位于空容器的开口处；同一锚点的第二次
             * 插入以逗号链接（两个脚手架成员追加进同一个原本为空的对象绝不
             * 可裸拼接）。
             */
            void insert(
                std::size_t        at,
                const std::string& text,
                bool               first_in_container)
            {
                for (SettingsEdit& e : inserts_)
                {
                    if (e.begin == at && e.end == at)
                    {
                        e.replacement =
                            std::format("{},{}", e.replacement, text);
                        return;
                    }
                }
                inserts_.push_back(
                    SettingsEdit{
                        at,
                        at,
                        (first_in_container ? "" : ",") + text});
            }

            /**
             * @brief 施加一切编辑并返回重写后的文档。
             *
             * @internal
             * 与插入同偏移的清除在排序中胜出（更大 end 在前）——恰是"删旧
             * 自有条目、再把新条目放进原位"的情形；防御上绝不拼接过界。
             */
            [[nodiscard]]
            auto render() -> std::string
            {
                std::vector<SettingsEdit> all = erases_;
                all.insert(all.end(), inserts_.begin(), inserts_.end());
                std::ranges::sort(
                    all,
                    [](const SettingsEdit& a, const SettingsEdit& b)
                    {
                        if (a.begin != b.begin)
                        {
                            return a.begin > b.begin; // 最晚偏移在前
                        }
                        return a.end > b.end;
                    });
                std::string out = text_;
                for (const SettingsEdit& e : all)
                {
                    if (e.begin > e.end || e.end > out.size())
                    {
                        continue;
                    }
                    out.replace(e.begin, e.end - e.begin, e.replacement);
                }
                return out;
            }

        private:
            std::string               text_;
            std::vector<SettingsEdit> erases_;
            std::vector<SettingsEdit> inserts_;
        };

        /**
         * @brief 一条受管钩子条目的规格。
         *
         * @internal
         * script 是 .ccg/hooks 内的蹦床文件名（其词干兼作所有权针）；action
         * 是蹦床转发到的 `ccg hook <action>` 处理器（插件渠道以那种方式拼写
         * 命令——两种拼写都认作我们的，故 uninstall 会扫除两个渠道的设置
         * 条目）。
         */
        struct HookSpec
        {
            const char* event;
            const char* script;
            const char* action;
            const char* matcher; // nullptr = 事件无需 matcher
            int         timeout_seconds;
            const char* status_message; // nullptr = 无
        };

        inline constexpr HookSpec HOOK_SPECS[] = {
            // 宿主硬超时 10s：处理器内部最多等 update 9s，到点只 detach、绝不
            // kill——后台 update 继续跑完（租约协议保证 detach
            // 后独立完成）。因此这里
            // 必须略大于 9s：hook 仍要先于宿主返回并注入那行"后台继续"。
            // 匹配器在四种编辑工具之外还有四种搜索工具：它们跑完之后处理
            // 器只去钩子库看一眼有没有晚到的正则结果（有就认领、注入），
            // 不刷新库、不捎带摘要。文案对编辑与搜索两种用途都如实。
            {"PostToolUse",
             "ccg-posttooluse",
             "posttooluse",
             "Edit|Write|MultiEdit|Update|Grep|Bash|PowerShell|Search",
             10,
             "ccg: 正在处理代码图..."},
            {"SessionStart",
             "ccg-sessionstart",
             "sessionstart",
             nullptr,
             15,
             "ccg: 正在读取代码数据库状态..."},
            // UserPromptSubmit 不支持 matcher（写了也会被静默忽略）；宿主的
            // 30s 默认上限不采用，处理器内部软截止 6s、仍在跑时毫秒级返回。
            {"UserPromptSubmit",
             "ccg-userpromptsubmit",
             "userpromptsubmit",
             nullptr,
             8,
             "ccg: 正在汇总索引结论..."},
            // Grep 期注入（五行注入口径）：命中才注入。标识符链与多词
            // 路径全程进程内查库，典型耗时毫秒级；受限正则路径在拿得到工具
            // 调用编号时由启动器派工作进程去查，启动器最多等一段时限，超
            // 时由搜索后钩子补送，每条记录只认领一次。
            // 监听面六工具（Grep 原生 + Bash/PowerShell 命令行里的 rg 与
            // Select-String + Search 载荷直读 + Read/Glob 纯投递载体）：
            // Bash/PowerShell 先过微秒级触发词预筛，非查找命令不付解析
            // 成本；Read/Glob 不做意图提取不做符号查询，进处理器即走
            // digest 快速投递检查（无人值守会话的末批积压借此投递）；
            // matcher 多值写法与上面 PostToolUse 条目同款（宿主按
            // tool_name 正则评估）。
            {"PreToolUse",
             "ccg-pretooluse",
             "pretooluse",
             "Grep|Bash|PowerShell|Search|Read|Glob",
             10,
             "ccg: 正在查代码图..."},
            // 搜索类工具失败时也补送晚到的正则结果：处理器动作与蹦床脚本
            // 和上面的搜索后条目是同一个（蹦床脚本按脚本名就能定位，不需要
            // 新脚本文件），只是事件不同；它的负载没有编辑，处理器只走记
            // 录分支。追加在表的末尾：既有条目的下标不变（单元测试按下标
            // 取条目）。
            {"PostToolUseFailure",
             "ccg-posttooluse",
             "posttooluse",
             "Grep|Bash|PowerShell|Search",
             10,
             "ccg: 正在处理代码图..."},
        };

        /** @brief 命令文本是否属于本规格（按两种拼写之一的针匹配）。 */
        [[nodiscard]]
        auto is_our_command(std::string_view command, const HookSpec& spec)
            -> bool
        {
            const std::string direct = std::format("ccg hook {}", spec.action);
            return command.find(spec.script) != std::string_view::npos
                   || command.find(direct) != std::string_view::npos;
        }

        /** @brief 作用域选择所解析到的设置文件。 */
        [[nodiscard]]
        auto settings_path(const Invocation& inv) -> fs::path
        {
            if (inv.hook_user)
            {
                return cg::util::platform::home_directory() / ".claude"
                       / "settings.json";
            }
            return fs::path{".claude"} / "settings.json";
        }

        /**
         * @brief 在运行中的可执行文件旁定位规格的蹦床脚本（发布布局：
         *        `<dir>`/ccg(.exe) + `<dir>`/.ccg/hooks/）。
         *
         * @internal
         * 故障关闭：脚本缺失即中止注册，绝不把死路径写进设置文件。脚本变体
         * 跟随可执行文件自身的后缀：.exe 随附 .cmd 蹦床、普通二进制随附
         * .sh。从文件名而非平台 ifdef 推导，使该规则在任何宿主上可测试。
         */
        [[nodiscard]]
        auto script_path_for(const HookSpec& spec) -> fs::path
        {
            const fs::path exe = cg::util::platform::executable_path();
            if (exe.empty())
            {
                throw std::runtime_error(
                    "cannot determine this executable's location (platform "
                    "lookup failed); hook registration needs the .ccg "
                    "directory beside the ccg binary");
            }
            const std::string suffix =
                exe.extension() == ".exe" ? ".cmd" : ".sh";
            return exe.parent_path() / ".ccg" / "hooks"
                   / (std::string{spec.script} + suffix);
        }

        /**
         * @brief 引号包裹的命令文本。
         *
         * @internal 通用分隔符使条目在 Claude Code 派发钩子命令的每种宿主
         * shell 里都可读且有效。格式化构造一律 std::format，不手写拼接。
         */
        [[nodiscard]]
        auto quote_command(const fs::path& script) -> std::string
        {
            return std::format("\"{}\"", script.generic_string());
        }

        /** @brief 规格的 matcher 条目 JSON 文本。 */
        [[nodiscard]]
        auto entry_text(const HookSpec& spec, const std::string& command)
            -> std::string
        {
            json::Object entry;
            if (spec.matcher != nullptr)
            {
                entry.set("matcher", spec.matcher);
            }
            json::Object hook;
            hook.set("type", "command");
            hook.set("command", command);
            hook.set(
                "timeout",
                static_cast<std::int64_t>(spec.timeout_seconds));
            if (spec.status_message != nullptr)
            {
                hook.set("statusMessage", spec.status_message);
            }
            json::Array hooks;
            hooks.add(std::move(hook));
            entry.set("hooks", std::move(hooks));
            return json::stringify(std::move(entry));
        }

        /**
         * @brief 遍历 hooks.`<event>`，为每条命令属于我们的条目记录清除。
         *
         * 完全没有命令留下的条目（这里的每条命令都被移除）整体清除——无论
         * 它原是我们的还是现在空了；从来没有命令数组的条目是外来的、留下。
         * 逐规格报告事件数组最后幸存条目的区间——新条目追加在其后的逗号
         * 安全锚点——并在 prune_empty 时清除清空的事件数组/清空的 hooks
         * 对象/清空的 "hooks" 成员（uninstall 的零残留 pass；install 保留
         * 它即将复用的脚手架）。
         */
        struct SweepResult
        {
            std::size_t              found_commands = 0; // 自有命令条目总数
            std::vector<std::size_t> removed_per_event;  // 对齐 HOOK_SPECS
            std::vector<std::optional<std::pair<std::size_t, std::size_t>>>
                last_kept; // 对齐 HOOK_SPECS
        };

        auto sweep_own_entries(
            const SettingsNode& root,
            SettingsEditor&     editor,
            bool                prune_empty) -> SweepResult
        {
            SweepResult       result;
            const std::size_t specs = std::size(HOOK_SPECS);
            result.removed_per_event.assign(specs, 0);
            result.last_kept.assign(specs, std::nullopt);
            if (root.type != SettingsNode::Type::Object)
            {
                return result;
            }
            const SettingsNode* hooks = root.member("hooks");
            if (hooks == nullptr || hooks->type != SettingsNode::Type::Object)
            {
                return result;
            }
            std::size_t hooks_members_remaining = hooks->keys.size();
            for (std::size_t s = 0; s < specs; ++s)
            {
                const HookSpec&     spec = HOOK_SPECS[s];
                const SettingsNode* event = hooks->member(spec.event);
                if (event == nullptr
                    || event->type != SettingsNode::Type::Array)
                {
                    continue;
                }
                std::size_t entries_remaining = event->elements.size();
                for (const SettingsNode& entry : event->elements)
                {
                    const SettingsNode* commands =
                        entry.type == SettingsNode::Type::Object
                            ? entry.member("hooks")
                            : nullptr;
                    if (commands == nullptr
                        || commands->type != SettingsNode::Type::Array)
                    {
                        result.last_kept[s] =
                            std::make_pair(entry.begin, entry.end);
                        continue;
                    }
                    std::size_t commands_remaining = commands->elements.size();
                    std::size_t removed_here = 0;
                    for (const SettingsNode& command : commands->elements)
                    {
                        if (command.type != SettingsNode::Type::Object)
                        {
                            continue;
                        }
                        const SettingsNode* command_text =
                            command.member("command");
                        if (command_text == nullptr
                            || command_text->type != SettingsNode::Type::String
                            || !is_our_command(command_text->text, spec))
                        {
                            continue;
                        }
                        editor.erase(command.begin, command.end);
                        ++result.found_commands;
                        ++result.removed_per_event[s];
                        ++removed_here;
                        --commands_remaining;
                    }
                    if (commands_remaining > 0)
                    {
                        result.last_kept[s] =
                            std::make_pair(entry.begin, entry.end);
                        continue;
                    }
                    if (removed_here > 0)
                    {
                        editor.erase(entry.begin, entry.end);
                        --entries_remaining;
                    }
                }
                if (entries_remaining == 0 && prune_empty)
                {
                    const auto it = std::ranges::find(
                        hooks->keys,
                        std::string_view{spec.event});
                    editor.erase(
                        hooks->key_begins[static_cast<std::size_t>(
                            it - hooks->keys.begin())],
                        event->end);
                    --hooks_members_remaining;
                    result.last_kept[s] = std::nullopt; // 成员即将消失
                }
            }
            if (hooks_members_remaining == 0 && prune_empty)
            {
                const auto it =
                    std::ranges::find(root.keys, std::string_view{"hooks"});
                editor.erase(
                    root.key_begins[static_cast<std::size_t>(
                        it - root.keys.begin())],
                    hooks->end);
            }
            return result;
        }

        /**
         * @brief 为规格向 hooks.`<event>` 追加一条新 matcher 条目；hooks 对象
         *        存在而事件成员缺失时搭脚手架。
         *
         * @internal
         * 插入绝不打扰邻居：既有数组在其最后幸存条目之后增长（紧随锚点被
         * 清除的自有条目带走其前导逗号，而渲染 pass 先于本插入施加该清除，
         * 故本插入带来的逗号是唯一的一个）；两个规格向同一个（可能为空的）
         * hooks 对象搭脚手架时经编辑器的同锚合并链接成员。hooks 成员自身
         * 必须已存在——逐规格创建会铸造重复键，故 hook_install 为全部规格
         * 一次性组合它。外来的事件成员原样不动。
         */
        void append_entry(
            const SettingsNode&                                       root,
            SettingsEditor&                                           editor,
            const HookSpec&                                           spec,
            const std::string&                                        command,
            const std::optional<std::pair<std::size_t, std::size_t>>& last_kept)
        {
            if (root.type != SettingsNode::Type::Object)
            {
                return;
            }
            const std::string   entry = entry_text(spec, command);
            const SettingsNode* hooks = root.member("hooks");
            if (hooks == nullptr || hooks->type != SettingsNode::Type::Object)
            {
                return;
            }
            const SettingsNode* event = hooks->member(spec.event);
            if (event == nullptr)
            {
                const std::string member =
                    std::format("\"{}\": [{}]", spec.event, entry);
                editor.insert(
                    hooks->keys.empty() ? hooks->after_open
                                        : hooks->values.back().end,
                    member,
                    hooks->keys.empty());
                return;
            }
            if (event->type != SettingsNode::Type::Array)
            {
                return;
            }
            if (last_kept.has_value())
            {
                editor.insert(
                    last_kept->second,
                    entry,
                    /*first_in_container=*/false);
            }
            else
            {
                editor.insert(
                    event->after_open,
                    entry,
                    /*first_in_container=*/true);
            }
        }

        /**
         * @brief 读取并解析一个设置文件。
         *
         * root 为空 = 文件不存在；解析错误作为可行动的拒绝传播（无法理解时
         * 文件绝不被重写）。
         */
        struct SettingsFile
        {
            std::string                 text;
            std::optional<SettingsNode> root;
        };

        [[nodiscard]]
        auto load_settings(const fs::path& path) -> SettingsFile
        {
            std::error_code ec;
            if (!fs::exists(path, ec) || ec)
            {
                return {};
            }
            std::ifstream in{path, std::ios::binary};
            if (!in)
            {
                throw std::runtime_error(
                    std::format("cannot read '{}'", path.generic_string()));
            }
            SettingsFile file;
            file.text.assign(std::istreambuf_iterator<char>{in}, {});
            SettingsParser parser{file.text};
            file.root = parser.parse_document();
            return file;
        }

        void write_settings(const fs::path& path, const std::string& text)
        {
            std::error_code ec;
            const fs::path  parent = path.parent_path();
            if (!parent.empty())
            {
                fs::create_directories(parent, ec);
            }
            std::ofstream out{path, std::ios::binary | std::ios::trunc};
            if (!out)
            {
                throw std::runtime_error(
                    std::format("cannot write '{}'", path.generic_string()));
            }
            out << text;
            if (!text.empty() && text.back() != '\n')
            {
                out << '\n';
            }
        }

        /** @brief 为尚不存在的文件全新组合的设置文档。 */
        [[nodiscard]]
        auto fresh_document(const std::vector<std::string>& commands)
            -> std::string
        {
            std::string out = "{\n  \"hooks\": {\n";
            for (std::size_t i = 0; i < std::size(HOOK_SPECS); ++i)
            {
                out += std::format(
                    "    \"{}\": [{}]",
                    HOOK_SPECS[i].event,
                    entry_text(HOOK_SPECS[i], commands[i]));
                out += i + 1 < std::size(HOOK_SPECS) ? ",\n" : "\n";
            }
            out += "  }\n}\n";
            return out;
        }
    } // namespace detail
} // namespace cg::cli
