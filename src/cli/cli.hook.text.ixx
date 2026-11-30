/**
 * @module cg.cli.hook.text
 *
 * @brief 钩子家族的文本原语：裁剪家族、路径展示、字面量掩蔽、源码区间扫描、
 *        代码指纹与读文件。
 */
export module cg.cli.hook.text;

import std;
import cg.util;

export namespace cg::cli
{
    namespace detail
    {
        namespace fs = std::filesystem;

        /**
         * @brief 其编辑值得走符号影响面注入的文件扩展（主文件、头、模块单元）。
         *
         * 项目文件（.sln/.vcxproj/.props/...，cg::util::is_project_file）另走
         * 重采集联动通道，不在此列。其余一切（配置、文档、脚本、锁文件）使钩
         * 子静默。
         *
         * @internal 判定收编至 util 的扩展分类单点（is_hook_corpus_file）：
         * 旧本地表做字节精确比较，大写 .CPP 会被静默漏判（风险不对称——
         * 漏判使钩子对整个文件失明，多收由下游未跟踪判定吸收），收编后按
         * ASCII 折叠后缀判定。
         */
        [[nodiscard]]
        auto is_corpus_file(std::string_view path) -> bool
        {
            return cg::util::is_hook_corpus_file(path);
        }

        /**
         * @brief 把视图裁到 max 字节，裁剪时补省略号。
         *
         * @internal 绝不能按字节硬切：切点落在 UTF-8 多字节序列中间会产生
         * 非法编码，yyjson 写出会整体失败，整条注入退化成空行。切点先回退
         * 到码点边界，再优先在分隔符处下刀。
         */
        [[nodiscard]]
        auto clip(std::string_view s, std::size_t max) -> std::string
        {
            if (s.size() <= max)
            {
                return std::string{s};
            }
            std::size_t cut = max;
            while (cut > 0 && cut < s.size()
                   && cg::util::utf8_is_continuation(s[cut]))
            {
                --cut;
            }
            constexpr std::size_t LOOKBACK = 24;
            const std::size_t     floor = cut > LOOKBACK ? cut - LOOKBACK : 0;
            for (std::size_t i = cut; i > floor; --i)
            {
                const char c = s[i - 1];
                if (c == ';' || c == ',' || c == '\n' || c == ' ')
                {
                    cut = i;
                    break;
                }
                if (i >= 3)
                {
                    const std::string_view tail = s.substr(i - 3, 3);
                    if (tail == "；" || tail == "，" || tail == "、")
                    {
                        cut = i;
                        break;
                    }
                }
            }
            return std::string{s.substr(0, cut)} + "…";
        }

        /** @brief 路径用的尾裁变体：文件名是识别部分，故折叠长前缀而非名字。 */
        [[nodiscard]]
        auto clip_tail(std::string_view s, std::size_t max) -> std::string
        {
            if (s.size() <= max)
            {
                return std::string{s};
            }
            std::size_t start = s.size() - max;
            while (start < s.size() && cg::util::utf8_is_continuation(s[start]))
            {
                ++start;
            }
            return "…" + std::string{s.substr(start)};
        }

        /**
         * @brief 标识符用的中间省略：保留首尾，折叠中段。
         *
         * @internal 单片段的标识符（典型是 gtest 展开出的长夹具名）没有 `::`
         * 可折叠；只留尾部会把套件名整段丢掉，读者再也无法区分同一夹具下的
         * 用例。首尾都保留才能看出“哪个套件、哪个用例”。
         */
        [[nodiscard]]
        auto clip_middle(std::string_view s, std::size_t max) -> std::string
        {
            if (s.size() <= max)
            {
                return std::string{s};
            }
            if (max < 3)
            {
                return clip_tail(s, max);
            }
            const std::size_t budget = max - 1; // 留一个字符给省略号
            std::size_t       head = budget / 2;
            std::size_t       tail = budget - head;
            while (head > 0 && cg::util::utf8_is_continuation(s[head]))
            {
                --head;
            }
            std::size_t start = s.size() - tail;
            while (start < s.size() && cg::util::utf8_is_continuation(s[start]))
            {
                ++start;
            }
            if (start <= head)
            {
                return clip_tail(s, max);
            }
            return std::format("{}…{}", s.substr(0, head), s.substr(start));
        }

        /**
         * @brief 行尾的“等 N 项/个”计数后缀；没有则返回空视图。
         *
         * @internal 截断列表时把计数保留下来，读者仍知道真实规模，而不是只
         * 看到被砍掉的名单。
         */
        [[nodiscard]]
        auto trailing_count_suffix(std::string_view s) -> std::string_view
        {
            if (!s.ends_with("项") && !s.ends_with("个"))
            {
                return {};
            }
            const std::size_t unit_start = s.size() - 3;
            std::size_t       digits_end = unit_start;
            std::size_t       p = digits_end;
            while (p > 0 && std::isdigit(static_cast<unsigned char>(s[p - 1])))
            {
                --p;
            }
            if (p == digits_end || p < 2 || s[p - 1] != ' ')
            {
                return {};
            }
            --p;
            if (p >= 4 && s.substr(p - 3, 3) == "等" && s[p - 4] == ' ')
            {
                return s.substr(p - 4);
            }
            return {};
        }

        /** @brief 注入行裁剪：UTF-8 安全，并保留行尾的“等 N 项/个”计数。 */
        [[nodiscard]]
        auto clip_injection(std::string_view line, std::size_t max)
            -> std::string
        {
            if (line.size() <= max)
            {
                return std::string{line};
            }
            const std::string_view suffix = trailing_count_suffix(line);
            if (!suffix.empty() && suffix.size() + 4 < max)
            {
                const std::size_t head_budget = max - suffix.size() - 3;
                std::string       head = clip(
                    line.substr(0, line.size() - suffix.size()),
                    head_budget);
                head += suffix;
                return head;
            }
            return clip(line, max);
        }

        /**
         * @brief 限定名裁剪：优先在 `::` 边界下刀，保留最具体的尾部。
         *
         * @internal 从标识符中间截断（`ICSharpRuntimeBackend::Invo…`）对读者
         * 毫无用处；符号名的识别信息在尾部，故折叠前缀而不是尾巴。没有 `::`
         * 可折叠的单段长名（gtest 展开名）改用中间省略，避免把套件前缀整段
         * 丢掉。
         */
        [[nodiscard]]
        auto clip_qualified(std::string_view name, std::size_t max)
            -> std::string
        {
            if (name.size() <= max)
            {
                return std::string{name};
            }
            std::size_t start = 0;
            while (name.size() - start > max)
            {
                const std::size_t next = name.find("::", start + 1);
                if (next == std::string_view::npos)
                {
                    break;
                }
                start = next + 2;
            }
            if (start == 0 || name.size() - start > max)
            {
                return clip_middle(name, max);
            }
            return "…::" + std::string{name.substr(start)};
        }

        /**
         * @brief 路径比较键：反斜杠折成正斜杠，ASCII 小写。
         *
         * @internal 已收编至 util
         * 的比较规范化单点（cg::util::path_compare_key，
         * 路径规范化具名变体之一）；本名是钩子的既有调用面，转发保持调用点
         * 不动。
         */
        [[nodiscard]]
        auto path_compare_key(std::string_view path) -> std::string
        {
            return cg::util::path_compare_key(path);
        }

        /** @brief 路径末段（文件名与扩展）。 */
        [[nodiscard]]
        auto basename_of(std::string_view path) -> std::string
        {
            return std::string{cg::util::path_basename(path)};
        }

        /**
         * @brief 注入里展示的路径：优先相对当前工作目录，否则只留文件名。
         *
         * @internal Claude Code 以项目根为工作目录运行钩子；绝对路径的前缀对
         * 读者没有信息量，省略号还会被当成噪音。相对路径或末段文件名的长度
         * 可控，且仍能唯一定位到本次编辑的文件。
         */
        [[nodiscard]]
        auto display_path(std::string_view path) -> std::string
        {
            // 已是相对路径（少见，但库内路径可能如此）时原样展示。
            const bool absolute =
                path.size() >= 2
                && ((std::isalpha(static_cast<unsigned char>(path.front()))
                     && path[1] == ':')
                    || path.front() == '/' || path.front() == '\\');
            if (!absolute)
            {
                return cg::util::to_forward_slashes(path);
            }
            std::error_code ec;
            const fs::path  cwd = fs::current_path(ec);
            if (!ec)
            {
                const std::u8string utf8 = cwd.generic_u8string();
                std::string         cwd_key = path_compare_key(
                    std::string_view{
                        reinterpret_cast<const char*>(utf8.data()),
                        utf8.size()});
                while (!cwd_key.empty() && cwd_key.back() == '/')
                {
                    cwd_key.pop_back();
                }
                const std::string path_key = path_compare_key(path);
                if (!cwd_key.empty() && path_key.size() > cwd_key.size() + 1
                    && path_key.compare(0, cwd_key.size(), cwd_key) == 0
                    && path_key[cwd_key.size()] == '/')
                {
                    return cg::util::to_forward_slashes(
                        path.substr(cwd_key.size() + 1));
                }
            }
            return basename_of(path);
        }

        /** @brief 源码扫描器切出的区间种类。 */
        enum class SourceSpan : std::uint8_t
        {
            Code,         ///< 普通代码（注释与字面量之外的部分）
            LineComment,  ///< 行注释（含起始 `//`，不含行尾换行）
            BlockComment, ///< 块注释（含 `/*` 与 `*/`）
            Literal,      ///< 字符串/字符字面量（含两侧引号与转义序列）
            RawLiteral,   ///< 原始字符串（含编码前缀、定界符与全部内容）
        };

        /** @brief 标识符字符判定（字母/数字/下划线）。 */
        [[nodiscard]]
        auto is_ident_char(char c) -> bool
        {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
        }

        /**
         * @brief 发射 span_begin..at 的代码区间（空区间不发）。
         */
        template <typename Sink>
        auto emit_code_span_before(
            Sink&       sink,
            std::size_t span_begin,
            std::size_t at) -> void
        {
            if (at > span_begin)
            {
                sink(SourceSpan::Code, span_begin, at);
            }
        }

        /**
         * @brief 五状态源码扫描器：把文本切成无缝衔接的区间流回调给 sink。
         *
         * @internal mask_literals 与 code_fingerprint 的共享骨架：状态转移与
         * 区间边界只此一份，两个调用方各自只写输出策略。raw_strings 显式保留
         * 两家的口径差异——掩码必须识别原始字符串（含 `u8R"delim(` 前缀），
         * 否则 `R"(` 会被当成普通字符串而把后续代码吞掉；指纹刻意不识别，
         * 原始字符串里的 `//` 顶多让一次纯注释编辑提示失效，误识别反而会吞
         * 掉真代码。sink(kind, begin, end) 收到的区间按升序覆盖全文且互不
         * 重叠；未闭合的注释/字面量照常切出到文本末尾。
         */
        template <typename Sink>
        auto scan_source_spans(
            std::string_view text,
            bool             raw_strings,
            Sink&&           sink) -> void
        {
            enum class State : std::uint8_t
            {
                Code,
                LineComment,
                BlockComment,
                String,
                Char,
            };
            State       state = State::Code;
            std::size_t span_begin = 0; // 当前未发射区间的起点
            for (std::size_t i = 0; i < text.size(); ++i)
            {
                const char c = text[i];
                const char next = i + 1 < text.size() ? text[i + 1] : '\0';
                switch (state)
                {
                case State::Code:
                    if (c == '/' && next == '/')
                    {
                        emit_code_span_before(sink, span_begin, i);
                        span_begin = i;
                        ++i;
                        state = State::LineComment;
                    }
                    else if (c == '/' && next == '*')
                    {
                        emit_code_span_before(sink, span_begin, i);
                        span_begin = i;
                        ++i;
                        state = State::BlockComment;
                    }
                    else if (raw_strings && c == 'R' && next == '"')
                    {
                        // 前缀合法性：`R"`、`uR"`、`UR"`、`LR"`、`u8R"`。
                        const char prev = i > 0 ? text[i - 1] : '\0';
                        const bool bare = i == 0 || !is_ident_char(prev);
                        const bool u8_prefix =
                            i >= 2 && text[i - 1] == '8' && text[i - 2] == 'u'
                            && (i < 3 || !is_ident_char(text[i - 3]));
                        const bool simple_prefix =
                            i >= 1
                            && (prev == 'u' || prev == 'U' || prev == 'L')
                            && (i < 2 || !is_ident_char(text[i - 2]));
                        const std::size_t seg = text.find('(', i + 2);
                        bool raw = (bare || u8_prefix || simple_prefix)
                                   && seg != std::string_view::npos
                                   && seg - (i + 2) <= 16;
                        for (std::size_t k = i + 2; raw && k < seg; ++k)
                        {
                            const char d = text[k];
                            if (d == ' ' || d == '\\' || d == ')' || d == '('
                                || d == '\t' || d == '\n' || d == '\r')
                            {
                                raw = false;
                            }
                        }
                        if (raw)
                        {
                            const std::string_view delim =
                                text.substr(i + 2, seg - (i + 2));
                            std::string close{")"};
                            close.append(delim);
                            close.push_back('"');
                            const std::size_t end = text.find(close, seg + 1);
                            const std::size_t stop =
                                end == std::string_view::npos
                                    ? text.size()
                                    : end + close.size();
                            std::size_t begin = i;
                            if (u8_prefix)
                            {
                                begin = i - 2;
                            }
                            else if (simple_prefix)
                            {
                                begin = i - 1;
                            }
                            // 编码前缀字符（u8R/uR/UR/LR 的前半段）此前被当作
                            // 代码流过，这里把区间起点回拨，划进字面量。
                            emit_code_span_before(sink, span_begin, begin);
                            sink(SourceSpan::RawLiteral, begin, stop);
                            span_begin = stop;
                            i = stop > 0 ? stop - 1 : 0;
                        }
                        else
                        {
                            // 非法前缀/定界符：`R"` 恰好自成一个两字符字面量
                            // （R 进串、紧随的引号闭串），括号部分退回代码。
                            emit_code_span_before(sink, span_begin, i);
                            sink(SourceSpan::Literal, i, i + 2);
                            span_begin = i + 2;
                            ++i;
                        }
                    }
                    else if (c == '"')
                    {
                        emit_code_span_before(sink, span_begin, i);
                        span_begin = i;
                        state = State::String;
                    }
                    else if (c == '\'')
                    {
                        emit_code_span_before(sink, span_begin, i);
                        span_begin = i;
                        state = State::Char;
                    }
                    break;
                case State::LineComment:
                    if (c == '\n')
                    {
                        sink(SourceSpan::LineComment, span_begin, i);
                        span_begin = i;
                        state = State::Code;
                    }
                    break;
                case State::BlockComment:
                    if (c == '*' && next == '/')
                    {
                        sink(SourceSpan::BlockComment, span_begin, i + 2);
                        ++i;
                        span_begin = i + 1;
                        state = State::Code;
                    }
                    break;
                case State::String:
                case State::Char:
                {
                    const char quote = state == State::String ? '"' : '\'';
                    if (c == '\\' && next != '\0')
                    {
                        ++i;
                    }
                    else if (c == quote)
                    {
                        sink(SourceSpan::Literal, span_begin, i + 1);
                        span_begin = i + 1;
                        state = State::Code;
                    }
                    break;
                }
                }
            }
            // 截断文件留下的未闭合区间照实切出（孤引号/未终结注释）。
            if (state == State::Code)
            {
                emit_code_span_before(sink, span_begin, text.size());
            }
            else
            {
                const auto kind =
                    state == State::LineComment    ? SourceSpan::LineComment
                    : state == State::BlockComment ? SourceSpan::BlockComment
                                                   : SourceSpan::Literal;
                sink(kind, span_begin, text.size());
            }
        }

        /**
         * @brief 把注释与字符串/字符/原始字符串字面量内容替换为空格。
         *
         * @internal 保留换行与字节长度，故掩码文本与原文同下标。引用扫描若直接
         * 在原文上匹配，`R"(...)` 里的 `R`、日志文本里的字段名都会被当成代码
         * 引用；先掩码再匹配可以根除这类假命中。输出策略：代码区间原样保留，
         * 其余区间除换行外就地置空格（原始字符串识别开关见
         * scan_source_spans）。
         */
        [[nodiscard]]
        auto mask_literals(std::string_view text) -> std::string
        {
            std::string out{text};
            scan_source_spans(
                text,
                /*raw_strings=*/true,
                [&out](SourceSpan kind, std::size_t begin, std::size_t end)
                {
                    if (kind == SourceSpan::Code)
                    {
                        return;
                    }
                    for (std::size_t k = begin; k < end; ++k)
                    {
                        if (out[k] != '\n' && out[k] != '\r')
                        {
                            out[k] = ' ';
                        }
                    }
                });
            return out;
        }

        /** @brief name 在已掩码文本中以独立标识符出现的位置。 */
        [[nodiscard]]
        auto identifier_position_masked(
            std::string_view masked,
            std::string_view name) -> std::optional<std::size_t>
        {
            if (name.empty())
            {
                return std::nullopt;
            }
            for (std::size_t pos = masked.find(name);
                 pos != std::string_view::npos;
                 pos = masked.find(name, pos + 1))
            {
                const bool left_ok =
                    pos == 0
                    || !(
                        std::isalnum(
                            static_cast<unsigned char>(masked[pos - 1]))
                        || masked[pos - 1] == '_');
                const std::size_t end = pos + name.size();
                const bool        right_ok =
                    end >= masked.size()
                    || !(
                        std::isalnum(static_cast<unsigned char>(masked[end]))
                        || masked[end] == '_');
                if (left_ok && right_ok)
                {
                    return pos;
                }
            }
            return std::nullopt;
        }

        /** @brief name 以独立标识符出现的位置（跳过注释与字面量）。 */
        [[nodiscard]]
        auto identifier_position(std::string_view text, std::string_view name)
            -> std::optional<std::size_t>
        {
            return identifier_position_masked(mask_literals(text), name);
        }

        /** @brief name 是否以独立标识符（前后非标识符字符）出现在文本中。 */
        [[nodiscard]]
        auto line_has_identifier(std::string_view text, std::string_view name)
            -> bool
        {
            return identifier_position(text, name).has_value();
        }

        /** @brief 读取盘上文本；失败返回 nullopt（util
         * 单点转发的既有名字别名）。 */
        [[nodiscard]]
        auto read_text_file(const std::string& path)
            -> std::optional<std::string>
        {
            return cg::util::read_text_file(path);
        }

        /**
         * @brief 去掉注释与全部空白后的代码指纹。
         *
         * @internal 用于识别纯注释/空白编辑：token 序列未变即符号契约未变。
         * 字符串/字符字面量逐字保留（含其中的 `//`，故 `"//"` 不会被判成
         * 注释）；注释区间整段丢弃。原始字符串刻意不做特殊处理——最坏情况
         * 是失去这次提示，而不是误报（与掩码侧的口径差异见
         * scan_source_spans）。
         */
        [[nodiscard]]
        auto code_fingerprint(std::string_view code) -> std::string
        {
            std::string out;
            out.reserve(code.size());
            scan_source_spans(
                code,
                /*raw_strings=*/false,
                [&out,
                 code](SourceSpan kind, std::size_t begin, std::size_t end)
                {
                    switch (kind)
                    {
                    case SourceSpan::Code:
                        for (std::size_t i = begin; i < end; ++i)
                        {
                            if (!std::isspace(
                                    static_cast<unsigned char>(code[i])))
                            {
                                out.push_back(code[i]);
                            }
                        }
                        break;
                    case SourceSpan::Literal:
                        out.append(code.substr(begin, end - begin));
                        break;
                    case SourceSpan::LineComment:
                    case SourceSpan::BlockComment:
                    case SourceSpan::RawLiteral:
                        break;
                    }
                });
            return out;
        }

        /** @brief 把一段文本按行切分（保留空行）。 */
        [[nodiscard]]
        auto split_lines(std::string_view text) -> std::vector<std::string_view>
        {
            std::vector<std::string_view> lines;
            std::size_t                   begin = 0;
            while (begin <= text.size())
            {
                const std::size_t end = text.find('\n', begin);
                std::string_view  line = text.substr(
                    begin,
                    (end == std::string_view::npos ? text.size() : end)
                        - begin);
                if (!line.empty() && line.back() == '\r')
                {
                    line.remove_suffix(1);
                }
                lines.push_back(line);
                if (end == std::string_view::npos)
                {
                    break;
                }
                begin = end + 1;
            }
            return lines;
        }
    } // namespace detail
} // namespace cg::cli
