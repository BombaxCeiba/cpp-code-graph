/**
 * @module cg.util.cpplex
 *
 * @brief 轻量级 C++ 词法记号切分与规范化：把类型或模板实参的文字写法切成
 *        预处理记号序列并以单个空格连接，消除空白差异而完整保留字面量、
 *        预处理数字、标识符与多字符运算符边界。
 */
export module cg.util.cpplex;

import std;

export namespace cg::util::cpplex
{

    namespace detail
    {

        /** @brief 空白字符判定（不构成记号）。 */
        [[nodiscard]]
        constexpr auto is_space(char c) noexcept -> bool
        {
            return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v'
                   || c == '\f';
        }

        /** @brief ASCII 十进制数字判定。 */
        [[nodiscard]]
        constexpr auto is_ascii_digit(char c) noexcept -> bool
        {
            return c >= '0' && c <= '9';
        }

        /** @brief 可开启标识符或关键字的字符。 */
        [[nodiscard]]
        constexpr auto is_ident_start(char c) noexcept -> bool
        {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'
                   || c == '$' || static_cast<unsigned char>(c) >= 0x80;
        }

        /** @brief 可延续标识符或关键字的字符。 */
        [[nodiscard]]
        constexpr auto is_ident_cont(char c) noexcept -> bool
        {
            return is_ident_start(c) || is_ascii_digit(c);
        }

        /** @brief 原始字符串自定义分隔符允许出现的字符。 */
        [[nodiscard]]
        constexpr auto is_raw_delim_char(char c) noexcept -> bool
        {
            return !is_space(c) && c != '(' && c != ')' && c != '\\';
        }

        /** @brief 字面量编码与原始前缀的匹配结果。 */
        struct LiteralPrefix
        {
            std::size_t quote_pos = 0; ///< 开引号在输入串中的下标
            bool        is_raw = false;
        };

        /**
         * @brief 检查 start 处是否为带编码前缀或原始标记的字符串/字符字面量。
         *
         * 前缀后面紧跟的不是对应引号时返回空，交由调用方按普通标识符处理。
         */
        [[nodiscard]]
        constexpr auto match_literal_prefix(
            std::string_view text,
            std::size_t      start) noexcept -> std::optional<LiteralPrefix>
        {
            const std::string_view rest = text.substr(start);
            if (rest.starts_with("u8R\""))
            {
                return LiteralPrefix{.quote_pos = start + 3, .is_raw = true};
            }
            if (rest.starts_with("uR\"") || rest.starts_with("UR\"")
                || rest.starts_with("LR\""))
            {
                return LiteralPrefix{.quote_pos = start + 2, .is_raw = true};
            }
            if (rest.starts_with("R\""))
            {
                return LiteralPrefix{.quote_pos = start + 1, .is_raw = true};
            }
            if (rest.starts_with("u8\"") || rest.starts_with("u8'"))
            {
                return LiteralPrefix{.quote_pos = start + 2, .is_raw = false};
            }
            if (rest.starts_with("u\"") || rest.starts_with("u'")
                || rest.starts_with("U\"") || rest.starts_with("U'")
                || rest.starts_with("L\"") || rest.starts_with("L'"))
            {
                return LiteralPrefix{.quote_pos = start + 1, .is_raw = false};
            }
            return std::nullopt;
        }

        /** @brief 从已确认的标识符首字符起扫至标识符末尾。 */
        [[nodiscard]]
        constexpr auto scan_ident(
            std::string_view text,
            std::size_t      start) noexcept -> std::size_t
        {
            std::size_t pos = start + 1;
            while (pos < text.size() && is_ident_cont(text[pos]))
            {
                ++pos;
            }
            return pos;
        }

        /** @brief 吞入紧跟字面量闭引号后的用户定义字面量后缀。 */
        [[nodiscard]]
        constexpr auto skip_ud_suffix(
            std::string_view text,
            std::size_t      pos) noexcept -> std::size_t
        {
            if (pos < text.size() && is_ident_start(text[pos]))
            {
                return scan_ident(text, pos);
            }
            return pos;
        }

        /**
         * @brief 扫描普通字符串或字符字面量（含反斜杠转义与可选用户后缀）。
         *
         * @param text      完整输入文本。
         * @param quote_pos 开引号所在下标。
         * @param quote     引号字符（'"' 或 '\''）。
         * @return 字面量记号之后的下一个下标。
         */
        [[nodiscard]]
        constexpr auto scan_quoted(
            std::string_view text,
            std::size_t      quote_pos,
            char             quote) noexcept -> std::size_t
        {
            std::size_t pos = quote_pos + 1;
            while (pos < text.size())
            {
                const char ch = text[pos];
                if (ch == '\\' && pos + 1 < text.size())
                {
                    pos += 2;
                    continue;
                }
                ++pos;
                if (ch == quote)
                {
                    return skip_ud_suffix(text, pos);
                }
            }
            return text.size();
        }

        /**
         * @brief 扫描原始字符串字面量（支持任意自定义分隔符与可选用户后缀）。
         *
         * @param text      完整输入文本。
         * @param quote_pos 原始字符串开双引号的下标。
         * @return 原始字符串记号之后的下一个下标。
         */
        [[nodiscard]]
        constexpr auto scan_raw_string(
            std::string_view text,
            std::size_t      quote_pos) noexcept -> std::size_t
        {
            std::size_t open = quote_pos + 1;
            while (open < text.size() && text[open] != '('
                   && is_raw_delim_char(text[open]))
            {
                ++open;
            }
            if (open >= text.size() || text[open] != '(')
            {
                return scan_quoted(text, quote_pos, '"');
            }
            const std::string_view delim =
                text.substr(quote_pos + 1, open - (quote_pos + 1));
            std::size_t pos = open + 1;
            while (pos < text.size())
            {
                const std::size_t close = text.find(')', pos);
                if (close == std::string_view::npos)
                {
                    return text.size();
                }
                const std::size_t after_delim = close + 1 + delim.size();
                if (after_delim < text.size()
                    && text.compare(close + 1, delim.size(), delim) == 0
                    && text[after_delim] == '"')
                {
                    return skip_ud_suffix(text, after_delim + 1);
                }
                pos = close + 1;
            }
            return text.size();
        }

        /**
         * @brief 按 C++ 预处理数字规则扫描一个数字字面量记号。
         *
         * @internal 包含指数记号（e/E/p/P）后紧跟的正负号，以及单引号数字
         *           分隔符；因此 1e+5 是一个记号，而 1e + 5 拆成三个记号。
         */
        [[nodiscard]]
        constexpr auto scan_pp_number(
            std::string_view text,
            std::size_t      start) noexcept -> std::size_t
        {
            std::size_t pos = text[start] == '.' ? start + 2 : start + 1;
            while (pos < text.size())
            {
                const char ch = text[pos];
                if ((ch == 'e' || ch == 'E' || ch == 'p' || ch == 'P')
                    && pos + 1 < text.size()
                    && (text[pos + 1] == '+' || text[pos + 1] == '-'))
                {
                    pos += 2;
                    continue;
                }
                if (ch == '\'' && pos + 1 < text.size()
                    && (is_ascii_digit(text[pos + 1])
                        || is_ident_start(text[pos + 1])))
                {
                    pos += 2;
                    continue;
                }
                if (is_ident_cont(ch) || ch == '.')
                {
                    ++pos;
                    continue;
                }
                break;
            }
            return pos;
        }

        /**
         * @brief 按 C++ 运算符与标点表最长匹配返回当前位置标点记号的字节数。
         */
        [[nodiscard]]
        constexpr auto punctuator_length(std::string_view rest) noexcept
            -> std::size_t
        {
            if (rest.starts_with("%:%:"))
            {
                return 4;
            }
            constexpr std::string_view len3[] =
                {"...", "->*", "<<=", ">>=", "<=>"};
            for (const std::string_view op : len3)
            {
                if (rest.starts_with(op))
                {
                    return 3;
                }
            }
            constexpr std::string_view len2[] = {
                "::", ".*", "->", "++", "--", "<<", ">>", "<=", ">=",
                "==", "!=", "&&", "||", "+=", "-=", "*=", "/=", "%=",
                "^=", "&=", "|=", "##", "<:", ":>", "<%", "%>", "%:"};
            for (const std::string_view op : len2)
            {
                if (rest.starts_with(op))
                {
                    return 2;
                }
            }
            return 1;
        }

    } // namespace detail

    /**
     * @brief 把一段 C++ 类型或表达式文本切成记号切片序列。
     *
     * 五条规则：空白跳过；字符串与字符字面量（含编码前缀、转义与原始字符串）
     * 作为单个记号原样保留；数字按预处理数字走到头；标识符与关键字作为单个
     * 记号；标点按 C++ 运算符表最长匹配切分。返回的视图均直接指向 text。
     */
    [[nodiscard]]
    inline auto tokenize(std::string_view text) -> std::vector<std::string_view>
    {
        std::vector<std::string_view> out;
        std::size_t                   pos = 0;
        const std::size_t             n = text.size();
        while (pos < n)
        {
            const char ch = text[pos];
            if (detail::is_space(ch))
            {
                ++pos;
                continue;
            }
            if (ch == '"' || ch == '\'')
            {
                const std::size_t end = detail::scan_quoted(text, pos, ch);
                out.push_back(text.substr(pos, end - pos));
                pos = end;
                continue;
            }
            if (detail::is_ascii_digit(ch)
                || (ch == '.' && pos + 1 < n
                    && detail::is_ascii_digit(text[pos + 1])))
            {
                const std::size_t end = detail::scan_pp_number(text, pos);
                out.push_back(text.substr(pos, end - pos));
                pos = end;
                continue;
            }
            if (detail::is_ident_start(ch))
            {
                if (const std::optional<detail::LiteralPrefix> lit =
                        detail::match_literal_prefix(text, pos))
                {
                    const std::size_t end =
                        lit->is_raw
                            ? detail::scan_raw_string(text, lit->quote_pos)
                            : detail::scan_quoted(
                                  text,
                                  lit->quote_pos,
                                  text[lit->quote_pos]);
                    out.push_back(text.substr(pos, end - pos));
                    pos = end;
                    continue;
                }
                const std::size_t end = detail::scan_ident(text, pos);
                out.push_back(text.substr(pos, end - pos));
                pos = end;
                continue;
            }
            const std::size_t len = detail::punctuator_length(text.substr(pos));
            out.push_back(text.substr(pos, len));
            pos += len;
        }
        return out;
    }

    /**
     * @brief 把一组词法记号切片以单个空格拼接成规范文本。
     */
    [[nodiscard]]
    inline auto join_tokens(std::span<const std::string_view> tokens)
        -> std::string
    {
        if (tokens.empty())
        {
            return {};
        }
        std::size_t total = tokens.size() - 1;
        for (const std::string_view tok : tokens)
        {
            total += tok.size();
        }
        std::string out;
        out.reserve(total);
        for (std::size_t i = 0; i < tokens.size(); ++i)
        {
            if (i > 0)
            {
                out.push_back(' ');
            }
            out.append(tokens[i]);
        }
        return out;
    }

    /**
     * @brief 把文本切成词法记号后用单个空格连接，得到空白无关的规范文本。
     */
    [[nodiscard]]
    inline auto normalize_tokens(std::string_view text) -> std::string
    {
        const std::vector<std::string_view> tokens = tokenize(text);
        return join_tokens(tokens);
    }

} // namespace cg::util::cpplex
