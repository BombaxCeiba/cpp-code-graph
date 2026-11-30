/**
 * @module cg.util.shellscan.rg
 *
 * @brief rg 的旗标词表与参数解析：长选项、短选项、带值选项、打印即退出的元选
 *        项，以及 argv 到结构化查找请求的解析（宁漏勿猜的放弃原因口径）；另给各
 *        域共用的查表助手安家。
 */
export module cg.util.shellscan.rg;

import std;
import cg.util.shellscan.model;

export namespace cg::util::shellscan
{
    namespace detail
    {

        template <std::size_t N>
        [[nodiscard]]
        auto in_table(
            std::string_view needle,
            const std::string_view (&table)[N]) -> bool
        {
            return std::ranges::contains(table, needle);
        }

        /// parse_rg 的产出：reason 为空即成功，request 字段才有意义。
        struct RgParseOutcome
        {
            ShellRequest     request;
            std::string_view reason;
        };

    } // namespace detail

} // namespace cg::util::shellscan

namespace cg::util::shellscan
{
    namespace
    {

        /// rg 15.x 无值短选项（u 可堆叠：-uu）。
        constexpr std::string_view RG_FLAG_SHORT =
            "icslwsSnhHIFvVLoqzaZUpPuU0m-";

        /// rg 15.x 带值短选项。
        constexpr std::string_view RG_VALUE_SHORT = "efgtTABCMjE";

        /// rg 15.x 无值长选项。
        constexpr std::string_view RG_FLAG_LONG[] = {
            "count",
            "files-with-matches",
            "files-without-match",
            "word-regexp",
            "ignore-case",
            "case-sensitive",
            "smart-case",
            "fixed-strings",
            "no-heading",
            "heading",
            "line-number",
            "no-line-number",
            "column",
            "with-filename",
            "no-filename",
            "null",
            "text",
            "hidden",
            "no-hidden",
            "no-ignore",
            "no-ignore-vcs",
            "no-ignore-parent",
            "no-ignore-global",
            "invert-match",
            "only-matching",
            "quiet",
            "stats",
            "mmap",
            "no-mmap",
            "follow",
            "no-follow",
            "multiline",
            "multiline-dotall",
            "pcre2",
            "json",
            "pretty",
            "crlf",
            "no-unicode",
            "unicode",
            "byte-offset",
            "passthru",
            "replace",
            "trim",
            "block-buffered",
            "line-buffered",
            "sortr",
            "messages",
            "no-messages",
            "binary",
            "no-require-git",
            "require-git",
            "auto-hybrid-regex",
            "auto-regex",
            "no-pcre2",
        };

        /// rg 15.x 带值长选项。
        constexpr std::string_view RG_VALUE_LONG[] = {
            "regexp",
            "file",
            "glob",
            "type",
            "type-not",
            "type-list",
            "context",
            "before-context",
            "after-context",
            "max-count",
            "max-columns-preview",
            "max-columns",
            "max-depth",
            "max-filesize",
            "threads",
            "encoding",
            "engine",
            "pre",
            "pre-glob",
            "sort",
            "colors",
            "color",
            "separator",
            "field-context-separator",
            "hostname-bin",
            "username-bin",
            "dfa-size-limit",
            "regex-size-limit",
            "query-word",
            "queries",
            "seeders",
        };

        /// 打印即退出的元选项（无查找发生）。
        constexpr std::string_view RG_META_NOOP[] = {"version", "help"};

        /// 无 pattern 的列文件模式。
        constexpr std::string_view RG_FILES_MODE[] = {"files", "type-list"};

        [[nodiscard]]
        auto in_short_set(char c, std::string_view set) -> bool
        {
            return set.find(c) != std::string_view::npos;
        }

        /// parse_rg 的失败产出：request 字段无意义。
        [[nodiscard]]
        constexpr auto rg_fail(std::string_view why) -> detail::RgParseOutcome
        {
            return detail::RgParseOutcome{
                .request = ShellRequest{},
                .reason = why};
        }

        /// 长选项取值：等号后附着值直接成词，否则吞下一个参数词；
        /// 无值可取返回 nullopt（missing-value 由调用方落 reason）。
        [[nodiscard]]
        auto take_rg_value(
            bool                            has_eq,
            std::string_view                attached,
            const std::vector<std::string>& argv,
            std::size_t&                    i) -> std::optional<std::string>
        {
            if (has_eq)
            {
                return std::string{attached};
            }
            if (i + 1 >= argv.size())
            {
                return std::nullopt;
            }
            return argv[++i];
        }

    } // namespace

} // namespace cg::util::shellscan

export namespace cg::util::shellscan
{
    namespace detail
    {

        /**
         * @brief rg 的参数解析。
         *
         * argv 是已去掉命令名的静态参数串。放弃原因与矩阵口径逐字一致
         * （files-mode/meta-noop/pattern-from-file/invert/regex-dialect/
         * missing-value/no-pattern/control-char/too-long/unknown-flag）。
         */
        [[nodiscard]]
        auto parse_rg(const std::vector<std::string>& argv) -> RgParseOutcome
        {
            std::vector<std::string> patterns;
            std::vector<std::string> paths;
            std::vector<std::string> globs;
            std::vector<std::string> types;
            std::vector<std::string> positional;
            bool explicit_pattern = false; // -e/--regexp 出现过（与顺序无关）
            bool fixed = false;
            bool opts_done = false;

            for (std::size_t i = 0; i < argv.size(); ++i)
            {
                const std::string& a = argv[i];
                if (!opts_done && a == "--")
                {
                    opts_done = true;
                    continue;
                }
                if (!opts_done && a.starts_with("--"))
                {
                    const std::string_view body = std::string_view{a}.substr(2);
                    const std::size_t      eq = body.find('=');
                    const bool has_eq = eq != std::string_view::npos;
                    const std::string_view name =
                        has_eq ? body.substr(0, eq) : body;
                    const std::string_view attached =
                        has_eq ? body.substr(eq + 1) : std::string_view{};
                    if (in_table(name, RG_FILES_MODE))
                    {
                        return rg_fail("files-mode");
                    }
                    if (in_table(name, RG_META_NOOP))
                    {
                        return rg_fail("meta-noop");
                    }
                    if (name == "regexp")
                    {
                        const auto value =
                            take_rg_value(has_eq, attached, argv, i);
                        if (!value.has_value())
                        {
                            return rg_fail("missing-value");
                        }
                        explicit_pattern = true;
                        patterns.push_back(std::move(*value));
                    }
                    else if (name == "file")
                    {
                        return rg_fail("pattern-from-file");
                    }
                    else if (name == "glob")
                    {
                        const auto value =
                            take_rg_value(has_eq, attached, argv, i);
                        if (!value.has_value())
                        {
                            return rg_fail("missing-value");
                        }
                        globs.push_back(std::move(*value));
                    }
                    else if (name == "type" || name == "type-not")
                    {
                        const auto value =
                            take_rg_value(has_eq, attached, argv, i);
                        if (!value.has_value())
                        {
                            return rg_fail("missing-value");
                        }
                        if (name == "type")
                        {
                            types.push_back(std::move(*value));
                        }
                    }
                    else if (name == "invert-match")
                    {
                        return rg_fail("invert");
                    }
                    else if (name == "fixed-strings")
                    {
                        fixed = true;
                    }
                    else if (name == "pcre2")
                    {
                        return rg_fail("regex-dialect");
                    }
                    else if (in_table(name, RG_FLAG_LONG))
                    {
                        // 已知无值长选项：忽略。
                    }
                    else if (in_table(name, RG_VALUE_LONG))
                    {
                        if (!has_eq)
                        {
                            if (i + 1 >= argv.size())
                            {
                                return rg_fail("missing-value");
                            }
                            ++i; // 吞掉值
                        }
                    }
                    else
                    {
                        return rg_fail("unknown-flag");
                    }
                    continue;
                }
                if (!opts_done && a.starts_with("-") && a != "-")
                {
                    bool cluster_done = false;
                    for (std::size_t j = 1; j < a.size() && !cluster_done;)
                    {
                        const char c = a[j];
                        if (c == 'e' || c == 'g' || c == 't' || c == 'T')
                        {
                            // 带值短选项：簇内附着余量或分离的下一个词。
                            const std::string_view rest =
                                std::string_view{a}.substr(j + 1);
                            std::string value;
                            if (!rest.empty())
                            {
                                value.assign(rest);
                            }
                            else
                            {
                                if (i + 1 >= argv.size())
                                {
                                    return rg_fail("missing-value");
                                }
                                value = argv[++i];
                            }
                            if (c == 'e')
                            {
                                explicit_pattern = true;
                                patterns.push_back(std::move(value));
                            }
                            else if (c == 'g')
                            {
                                globs.push_back(std::move(value));
                            }
                            else if (c == 't')
                            {
                                types.push_back(std::move(value));
                            }
                            cluster_done = true;
                        }
                        else if (c == 'f')
                        {
                            return rg_fail("pattern-from-file");
                        }
                        else if (c == 'v')
                        {
                            return rg_fail("invert");
                        }
                        else if (c == 'P')
                        {
                            return rg_fail("regex-dialect");
                        }
                        else if (c == 'F')
                        {
                            fixed = true;
                            ++j;
                        }
                        else if (in_short_set(c, RG_VALUE_SHORT))
                        {
                            // 通用带值短选项：附着余量或吞下一个词。
                            if (j + 1 < a.size())
                            {
                                cluster_done = true;
                            }
                            else
                            {
                                if (i + 1 >= argv.size())
                                {
                                    return rg_fail("missing-value");
                                }
                                ++i;
                                cluster_done = true;
                            }
                        }
                        else if (in_short_set(c, RG_FLAG_SHORT))
                        {
                            ++j;
                        }
                        else
                        {
                            return rg_fail("unknown-flag");
                        }
                    }
                    continue;
                }
                // 位置参数先暂存：是否当路径取决于 -e/--regexp 是否出现，
                // 而它与位置参数的先后顺序无关（rg 真实语义）。
                positional.push_back(a);
            }

            if (!positional.empty())
            {
                if (explicit_pattern)
                {
                    paths.insert(
                        paths.end(),
                        std::make_move_iterator(positional.begin()),
                        std::make_move_iterator(positional.end()));
                }
                else
                {
                    patterns.push_back(std::move(positional.front()));
                    paths.insert(
                        paths.end(),
                        std::make_move_iterator(positional.begin() + 1),
                        std::make_move_iterator(positional.end()));
                }
            }

            if (patterns.empty())
            {
                return rg_fail("no-pattern");
            }
            for (const std::string& p : patterns)
            {
                for (const char ch : p)
                {
                    if (static_cast<unsigned char>(ch) < 32
                        || static_cast<unsigned char>(ch) == 127)
                    {
                        return rg_fail("control-char");
                    }
                }
                if (p.size() > 256)
                {
                    return rg_fail("too-long");
                }
            }
            ShellRequest request;
            request.engine = Engine::Rg;
            request.patterns = std::move(patterns);
            request.single = request.patterns.size() == 1;
            request.fixed = fixed;
            request.paths = std::move(paths);
            request.globs = std::move(globs);
            request.types = std::move(types);
            request.path_kind = PathKind::None;
            return RgParseOutcome{.request = std::move(request), .reason = {}};
        }

    } // namespace detail

} // namespace cg::util::shellscan
