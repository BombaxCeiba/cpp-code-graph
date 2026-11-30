/**
 * @module cg.util.shellscan.powershell
 *
 * @brief PowerShell 命令的提取：经进程内引擎宿主取回垫片产出的查找请求 JSON 并
 *        回读成请求；另含 Search 工具载荷的候选字段直读。
 */
export module cg.util.shellscan.powershell;

import std;
import cg.util.json;
import cg.util.cshost;
import cg.util.shellscan.model;

export namespace cg::util::shellscan
{

    /**
     * @brief 从一条 PowerShell 命令文本提取全部 Select-String 查找请求。
     *
     * 解析由进程内真引擎承担（引擎级正确性，与真实 PowerShell 一致）；
     * 引擎不可用或加载前预筛未命中时返回空请求（静默方向）。
     */
    [[nodiscard]]
    auto extract_ps_queries(std::string_view command) -> ShellExtractOutcome;

    /**
     * @brief Search 工具载荷的字段直读适配。
     *
     * Search 工具未在本环境注册（三渠道核实），按官方契约防御式
     * 实现：依次尝试 query/pattern/q 三个候选字段名，取第一个存在的
     * 字符串值作为查找文本；全部缺失或非字符串时静默放弃。可选的
     * path 字段（与 Grep 工具同形）作为单条路径提示带上。
     */
    [[nodiscard]]
    auto search_tool_queries(const json::ValueView& tool_input)
        -> ShellExtractOutcome;

} // namespace cg::util::shellscan

namespace cg::util::shellscan
{
    namespace
    {

        /// shim JSON 的 path_kind 字符串到枚举。
        [[nodiscard]]
        auto parse_path_kind(std::string_view text) -> PathKind
        {
            if (text == "stdin-pipe")
            {
                return PathKind::StdinPipe;
            }
            if (text == "after-cd")
            {
                return PathKind::AfterCd;
            }
            return PathKind::None;
        }

        [[nodiscard]]
        auto strings_from_array(const json::ValueView& array)
            -> std::optional<std::vector<std::string>>
        {
            std::vector<std::string> out;
            const std::size_t        count = array.size();
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto element = array.at(i);
                if (!element.has_value() || !element->is_string())
                {
                    return std::nullopt;
                }
                out.emplace_back(*element->as_string());
            }
            return out;
        }

        [[nodiscard]]
        auto request_from_json(const json::ValueView& obj)
            -> std::optional<ShellRequest>
        {
            ShellRequest request;
            if (const auto engine = obj.get("engine");
                engine.has_value() && engine->is_string())
            {
                if (*engine->as_string() == "select-string")
                {
                    request.engine = Engine::SelectString;
                }
            }
            if (const auto patterns = obj.get("patterns");
                patterns.has_value() && patterns->is_array())
            {
                request.patterns = strings_from_array(*patterns).value_or({});
            }
            if (const auto single = obj.get("single");
                single.has_value() && single->is_bool())
            {
                request.single = *single->as_bool();
            }
            else
            {
                request.single = request.patterns.size() == 1;
            }
            if (const auto fixed = obj.get("fixed");
                fixed.has_value() && fixed->is_bool())
            {
                request.fixed = *fixed->as_bool();
            }
            if (const auto paths = obj.get("paths");
                paths.has_value() && paths->is_array())
            {
                request.paths = strings_from_array(*paths).value_or({});
            }
            if (const auto globs = obj.get("globs");
                globs.has_value() && globs->is_array())
            {
                request.globs = strings_from_array(*globs).value_or({});
            }
            if (const auto types = obj.get("types");
                types.has_value() && types->is_array())
            {
                request.types = strings_from_array(*types).value_or({});
            }
            if (const auto kind = obj.get("path_kind");
                kind.has_value() && kind->is_string())
            {
                request.path_kind = parse_path_kind(*kind->as_string());
            }
            if (const auto hint = obj.get("cwd_hint");
                hint.has_value() && hint->is_string())
            {
                request.cwd_hint = std::string{*hint->as_string()};
            }
            return request;
        }

    } // namespace

    auto extract_ps_queries(std::string_view command) -> ShellExtractOutcome
    {
        ShellExtractOutcome outcome;
        const auto          payload = cshost::parse_via_engine(command);
        if (!payload.has_value())
        {
            // 引擎不可用 / 预筛未命中 / 通道失败：静默空手（宁漏）。
            return outcome;
        }
        try
        {
            const json::Document  doc = json::Document::parse(*payload);
            const json::ValueView root = doc.root();
            if (!root.is_object())
            {
                return outcome;
            }
            if (const auto requests = root.get("requests");
                requests.has_value() && requests->is_array())
            {
                const std::size_t count = requests->size();
                for (std::size_t i = 0; i < count; ++i)
                {
                    if (const auto element = requests->at(i);
                        element.has_value())
                    {
                        if (const auto request = request_from_json(*element);
                            request.has_value())
                        {
                            outcome.requests.push_back(std::move(*request));
                        }
                    }
                }
            }
            if (const auto skip = root.get("skip");
                skip.has_value() && skip->is_string())
            {
                outcome.skip = std::string{*skip->as_string()};
            }
            if (const auto skip_all = root.get("skip_all");
                skip_all.has_value() && skip_all->is_string())
            {
                outcome.skip_all = std::string{*skip_all->as_string()};
            }
        }
        catch (const std::exception&)
        {
            // 协议解析失败按宁漏处理：空手退出。
            return ShellExtractOutcome{};
        }
        return outcome;
    }

    auto search_tool_queries(const json::ValueView& tool_input)
        -> ShellExtractOutcome
    {
        ShellExtractOutcome outcome;
        if (!tool_input.is_object())
        {
            return outcome;
        }
        // 防御式三候选字段：取第一个存在的字符串值。
        constexpr std::string_view CANDIDATES[] = {"query", "pattern", "q"};
        for (const std::string_view key : CANDIDATES)
        {
            const auto field = tool_input.get(key);
            if (!field.has_value() || !field->is_string())
            {
                continue;
            }
            const std::string_view text = *field->as_string();
            if (text.empty())
            {
                outcome.skip = "no-pattern";
                return outcome;
            }
            if (text.size() > 256)
            {
                outcome.skip = "too-long";
                return outcome;
            }
            for (const char ch : text)
            {
                if (static_cast<unsigned char>(ch) < 32
                    || static_cast<unsigned char>(ch) == 127)
                {
                    outcome.skip = "control-char";
                    return outcome;
                }
            }
            ShellRequest request;
            request.engine = Engine::SearchField;
            request.patterns.emplace_back(text);
            request.single = true;
            // 可选的 path 字段（与 Grep 工具同形）作为单条路径提示带上，
            // 交归一化闸门与 shell 臂同款把关（通配即拒）。
            if (const auto hint = tool_input.get("path");
                hint.has_value() && hint->is_string())
            {
                const std::string_view dir = *hint->as_string();
                if (!dir.empty())
                {
                    request.paths.emplace_back(dir);
                }
            }
            outcome.requests.push_back(std::move(request));
            return outcome;
        }
        return outcome;
    }

} // namespace cg::util::shellscan
