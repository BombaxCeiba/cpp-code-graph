/**
 * @module cg.cli.hook.edit
 *
 * @brief 钩子家族的编辑落点：从工具调用的载荷还原被编辑的行区间与编辑信息
 *        （含是否纯注释）。
 */
export module cg.cli.hook.edit;

import std;
import cg.util;
import cg.cli.hook.text;

export namespace cg::cli
{
    namespace detail
    {
        namespace json = cg::util::json;

        /** @brief 一次编辑在“编辑后文件”中的位置（1 基行号）。 */
        struct EditSpan
        {
            bool        have_line = false;
            std::size_t line = 1;  // 首个新增/变更行
            std::size_t lines = 1; // 变更行数
            bool        comment_only = false;
        };

        /** @brief 从 structuredPatch 的 hunks 取首个新增行；纯删除时取锚点。 */
        [[nodiscard]]
        auto span_from_patch(const json::ValueView& patch)
            -> std::optional<EditSpan>
        {
            if (!patch.is_array())
            {
                return std::nullopt;
            }
            EditSpan                   span;
            std::optional<std::size_t> deleted_anchor;
            for (std::size_t h = 0; h < patch.size(); ++h)
            {
                const auto hunk = patch.at(h);
                if (!hunk.has_value() || !hunk->is_object())
                {
                    continue;
                }
                std::int64_t line = 1;
                if (const auto start = hunk->get("newStart");
                    start.has_value() && start->is_number())
                {
                    line = start->as_int().value_or(1);
                }
                if (line < 1)
                {
                    line = 1;
                }
                const auto lines = hunk->get("lines");
                if (!lines.has_value() || !lines->is_array())
                {
                    span.have_line = true;
                    span.line = static_cast<std::size_t>(line);
                    return span;
                }
                for (std::size_t j = 0; j < lines->size(); ++j)
                {
                    const auto entry = lines->at(j);
                    if (!entry.has_value() || !entry->is_string())
                    {
                        continue;
                    }
                    const std::string_view text{*entry->as_string()};
                    if (text.empty())
                    {
                        continue;
                    }
                    if (text.front() == '+')
                    {
                        std::size_t added = 0;
                        for (std::size_t k = j; k < lines->size(); ++k)
                        {
                            const auto next = lines->at(k);
                            if (!next.has_value() || !next->is_string())
                            {
                                break;
                            }
                            const std::string_view next_text{
                                *next->as_string()};
                            if (next_text.empty() || next_text.front() != '+')
                            {
                                break;
                            }
                            ++added;
                        }
                        span.have_line = true;
                        span.line = static_cast<std::size_t>(line);
                        span.lines = std::max<std::size_t>(added, 1);
                        return span;
                    }
                    if (text.front() == '-')
                    {
                        // 纯删除：锚点是“被删行之后那一行”（编辑后坐标）。必须
                        // 在遇到首个 '-' 时就地记录；尾部上下文行会继续推进
                        // line，不能用遍历结束后的值。
                        if (!deleted_anchor.has_value())
                        {
                            deleted_anchor = static_cast<std::size_t>(line);
                        }
                        continue;
                    }
                    if (text.front() == ' ')
                    {
                        ++line;
                    }
                }
            }
            if (deleted_anchor.has_value())
            {
                span.have_line = true;
                span.line = *deleted_anchor;
                span.lines = 1;
                return span;
            }
            return std::nullopt;
        }

        /** @brief 文本在文件中的首次出现行（1 基）。 */
        [[nodiscard]]
        auto line_of_text(std::string_view file_text, std::string_view needle)
            -> std::optional<std::size_t>
        {
            if (needle.empty())
            {
                return std::nullopt;
            }
            const std::size_t pos = file_text.find(needle);
            if (pos == std::string_view::npos)
            {
                return std::nullopt;
            }
            return static_cast<std::size_t>(std::count(
                       file_text.begin(),
                       file_text.begin() + pos,
                       '\n'))
                   + 1;
        }

        /** @brief 两份文本的首个不同行（1 基）；相同返回 1。 */
        [[nodiscard]]
        auto first_different_line(
            std::string_view before,
            std::string_view after) -> std::size_t
        {
            const auto        a = split_lines(before);
            const auto        b = split_lines(after);
            const std::size_t limit = std::min(a.size(), b.size());
            for (std::size_t i = 0; i < limit; ++i)
            {
                if (a[i] != b[i])
                {
                    return i + 1;
                }
            }
            return limit + 1;
        }

        /** @brief 一次编辑的语义摘要：落点（编辑后行号）与是否只动了注释/空白。
         */
        struct EditInfo
        {
            EditSpan span;
            bool     comment_only = false;
        };

        /** @brief 从 JSON 对象成员取字符串；缺失/非字符串返回 ""。 */
        [[nodiscard]]
        auto member_string(const json::ValueView& object, std::string_view key)
            -> std::string
        {
            if (!object.is_object())
            {
                return {};
            }
            const auto value = object.get(key);
            if (!value.has_value() || !value->is_string())
            {
                return {};
            }
            return std::string{*value->as_string()};
        }

        /**
         * @brief 从工具调用载荷还原“改在哪一行、是否纯注释/空白”。
         *
         * @internal 首选 `tool_response.structuredPatch`（Edit/MultiEdit 的机器
         * 补丁，行号已是编辑后坐标）；缺失时退回把 `new_string` 定位到盘上
         * 文件；Write 则用 `originalFile` 与 `content` 的首个差异行。
         */
        [[nodiscard]]
        auto extract_edit_info(
            const json::ValueView&                tool_input,
            const std::optional<json::ValueView>& tool_response,
            const std::string&                    file_path,
            std::string_view                      tool_name) -> EditInfo
        {
            EditInfo info;
            bool     have_pair = false;
            bool     all_comment_only = true;

            const auto edits = tool_input.get("edits");
            if (edits.has_value() && edits->is_array() && edits->size() > 0)
            {
                for (std::size_t i = 0; i < edits->size(); ++i)
                {
                    const auto edit = edits->at(i);
                    if (!edit.has_value() || !edit->is_object())
                    {
                        all_comment_only = false;
                        continue;
                    }
                    const std::string old_text =
                        member_string(*edit, "old_string");
                    const std::string new_text =
                        member_string(*edit, "new_string");
                    const auto old_v = edit->get("old_string");
                    const auto new_v = edit->get("new_string");
                    if (!old_v.has_value() || !new_v.has_value())
                    {
                        all_comment_only = false;
                        continue;
                    }
                    have_pair = true;
                    if (code_fingerprint(old_text)
                        != code_fingerprint(new_text))
                    {
                        all_comment_only = false;
                    }
                }
            }
            else
            {
                const auto old_v = tool_input.get("old_string");
                const auto new_v = tool_input.get("new_string");
                if (old_v.has_value() && new_v.has_value() && old_v->is_string()
                    && new_v->is_string())
                {
                    have_pair = true;
                    const std::string old_text{*old_v->as_string()};
                    const std::string new_text{*new_v->as_string()};
                    all_comment_only = code_fingerprint(old_text)
                                       == code_fingerprint(new_text);
                }
            }
            info.comment_only = have_pair && all_comment_only;
            info.span.comment_only = info.comment_only;

            if (tool_response.has_value())
            {
                if (const auto patch = tool_response->get("structuredPatch");
                    patch.has_value())
                {
                    if (const auto span = span_from_patch(*patch))
                    {
                        info.span = *span;
                        info.span.comment_only = info.comment_only;
                        return info;
                    }
                }
            }

            if (cg::util::ascii_iequals(tool_name, "Write"))
            {
                const auto content = tool_input.get("content");
                const auto original = tool_response.has_value()
                                          ? tool_response->get("originalFile")
                                          : std::nullopt;
                if (content.has_value() && content->is_string()
                    && original.has_value() && original->is_string())
                {
                    const std::string before{*original->as_string()};
                    const std::string after{*content->as_string()};
                    info.span.have_line = true;
                    info.span.line = first_different_line(before, after);
                    info.span.lines = 1;
                    info.comment_only =
                        code_fingerprint(before) == code_fingerprint(after);
                    info.span.comment_only = info.comment_only;
                }
                return info;
            }

            std::string new_text;
            std::string old_text;
            if (edits.has_value() && edits->is_array() && edits->size() > 0)
            {
                const auto edit = edits->at(0);
                if (edit.has_value() && edit->is_object())
                {
                    new_text = member_string(*edit, "new_string");
                    old_text = member_string(*edit, "old_string");
                }
            }
            else
            {
                new_text = member_string(tool_input, "new_string");
                old_text = member_string(tool_input, "old_string");
            }
            if (!new_text.empty())
            {
                if (const auto file_text = read_text_file(file_path);
                    file_text.has_value())
                {
                    if (const auto line = line_of_text(*file_text, new_text);
                        line.has_value())
                    {
                        info.span.have_line = true;
                        info.span.line = *line;
                        info.span.lines = std::max<std::size_t>(
                            split_lines(new_text).size(),
                            1);
                    }
                    else if (!old_text.empty())
                    {
                        // 无 structuredPatch 的模拟/未落盘载荷：new_string
                        // 尚未出现 在盘上，但编辑点就是 old_string
                        // 当前所在行（纯注释/空白
                        // 插入不会把该行移走）。没有这一回退，锚点会整个丢失。
                        if (const auto old_line =
                                line_of_text(*file_text, old_text);
                            old_line.has_value())
                        {
                            info.span.have_line = true;
                            info.span.line = *old_line;
                            info.span.lines = std::max<std::size_t>(
                                split_lines(new_text).size(),
                                1);
                        }
                    }
                }
            }
            return info;
        }
    } // namespace detail
} // namespace cg::cli
