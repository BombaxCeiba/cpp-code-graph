/**
 * @module cg.cli.lookup.name
 *
 * @brief 钩子查找路径对符号名的两处形态判定：限定链从哪里切开、一个
 *        名字原样当作查找模式还能不能查回来。
 *
 * 纯字符串判定，不碰库、不读环境变量。符号名表存的是裸名，其中有两
 * 类名字容易被读错形态：模板实例名（尖括号里带双冒号，例如
 * nodes_of<sqlpp::value_t<T>>），以及带内嵌路径的描述型长名。
 */
export module cg.cli.lookup.name;

import std;
import cg.util;
import cg.util.cpplex;

namespace
{

    /** @brief 是否正则语法里在字符类之外带特殊含义的字符。 */
    [[nodiscard]]
    constexpr auto is_regex_special(char c) -> bool
    {
        constexpr std::string_view special = "\\^$*+?()[]{}|";
        return special.find(c) != std::string_view::npos;
    }

    /** @brief 是否控制字符（放进注入文本会破坏行结构）。 */
    [[nodiscard]]
    constexpr auto is_control_char(char c) -> bool
    {
        const auto value = static_cast<unsigned char>(c);
        return value < 0x20 || value == 0x7F;
    }

    /** @brief 整段是一个裸标识符：字母或下划线起头，其余为字母数字或
     *          下划线。 */
    [[nodiscard]]
    auto is_bare_identifier(std::string_view name) -> bool
    {
        if (name.empty()
            || !(
                std::isalpha(static_cast<unsigned char>(name[0]))
                || name[0] == '_'))
        {
            return false;
        }
        return std::ranges::all_of(
            name.substr(1),
            [](char c)
            {
                return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
            });
    }

    /**
     * @brief 判定记号是否为可出现在 `operator` 之后的标点运算符记号。
     *
     * @internal 排除作用域符、括号、分号与大括号等结构标点；圆括号与方括号
     *           运算符按成对记号单独识别，避免把未配对括号吞进运算符本体。
     */
    [[nodiscard]]
    auto is_overloadable_punct_token(std::string_view tok) noexcept -> bool
    {
        if (tok.empty() || tok == "::" || tok == ";" || tok == "{" || tok == "}"
            || tok == "#" || tok == "(" || tok == ")" || tok == "["
            || tok == "]" || tok == "." || tok == ".*" || tok == "...")
        {
            return false;
        }
        const unsigned char c = static_cast<unsigned char>(tok.front());
        return c < 0x80 && !std::isalnum(c) && c != '_' && c != '$' && c != '"'
               && c != '\'';
    }

    /**
     * @brief 若段首为 `operator` 运算符名，返回运算符本体之后的记号下标。
     *
     * @internal 直接消费词法切分结果识别 `operator()`、`operator[]`、
     *           `operator new[]`、`operator delete[]`、用户定义字面量与各类
     *           单/多字符标点运算符，防止把 `operator<`、`operator<<`、
     *           `operator<=>` 等本体里的尖括号误当成模板实参边界。
     */
    [[nodiscard]]
    auto skip_operator_tokens(
        std::span<const std::string_view> tokens,
        std::size_t                       start) -> std::size_t
    {
        if (start + 1 >= tokens.size() || tokens[start] != "operator")
        {
            return start;
        }
        const std::string_view op = tokens[start + 1];
        if ((op == "(" && start + 2 < tokens.size() && tokens[start + 2] == ")")
            || (op == "[" && start + 2 < tokens.size()
                && tokens[start + 2] == "]"))
        {
            return start + 3;
        }
        if (op == "new" || op == "delete")
        {
            if (start + 3 < tokens.size() && tokens[start + 2] == "["
                && tokens[start + 3] == "]")
            {
                return start + 4;
            }
            return start + 2;
        }
        if (op.starts_with('"'))
        {
            if (op == "\"\"" && start + 2 < tokens.size()
                && is_bare_identifier(tokens[start + 2]))
            {
                return start + 3;
            }
            return start + 2;
        }
        if (is_overloadable_punct_token(op))
        {
            return start + 2;
        }
        return start;
    }

    /** @brief 按记号视图在原始输入中的首尾偏移截取基础名原串。 */
    [[nodiscard]]
    auto slice_raw_tokens(
        std::string_view                  raw,
        std::span<const std::string_view> tokens,
        std::size_t                       first,
        std::size_t                       last) -> std::string
    {
        const std::size_t begin =
            static_cast<std::size_t>(tokens[first].data() - raw.data());
        const std::size_t end =
            static_cast<std::size_t>(tokens[last].data() - raw.data())
            + tokens[last].size();
        return std::string{raw.substr(begin, end - begin)};
    }

} // namespace

export namespace cg::cli::detail
{

    /**
     * @brief 限定链分隔位置：尖括号之外最后一个双冒号的下标。
     *
     * @internal 查找路径把 A::b 形态拆成父链与裸名。模板实例名里的双冒号
     *           属于模板实参，不是分隔符：按最后一个双冒号切，会把
     *           nodes_of<sqlpp::value_t<T>> 切成父链 nodes_of<sqlpp 与裸名
     *           value_t<T>>，装载为空。尖括号按出现顺序计深度，多出的右
     *           尖括号不把深度压成负数。
     *
     * @param name 符号名或标识符链。
     * @return 分隔用双冒号的下标；尖括号之外没有双冒号时为空下标。
     */
    [[nodiscard]]
    auto chain_separator_of(std::string_view name) -> std::size_t
    {
        std::size_t depth = 0;
        std::size_t separator = std::string_view::npos;
        for (std::size_t i = 0; i + 1 < name.size(); ++i)
        {
            const char c = name[i];
            if (c == '<')
            {
                ++depth;
            }
            else if (c == '>')
            {
                depth = depth > 0 ? depth - 1 : 0;
            }
            else if (c == ':' && name[i + 1] == ':' && depth == 0)
            {
                separator = i;
            }
        }
        return separator;
    }

    /**
     * @brief 名字原样当作查找模式还能不能查回来：只看名字自身的形态。
     *
     * @internal 查找入口对模式有两道前置。裸标识符走标识符链查询，没有
     *           长度护栏，多长都查得回来。其余形态走受限正则路径：模式
     *           不能超过长度护栏；原样当正则用时必须还匹配名字自身，所
     *           以不能含正则特殊字符（点号通配任意字符，名字自身仍在命
     *           中之内）；装载按限定链切分，所以尖括号之外不能有双冒号。
     *           控制字符会破坏注入文本的行结构，一律不算。噪声词由调用
     *           方结合词表排除，本函数不看词表。
     *
     * @param name        符号名。
     * @param pattern_max 受限正则路径的模式字节长度上限。
     * @return 形态上能原样重查为真。
     */
    [[nodiscard]]
    auto requeryable_name_shape(std::string_view name, std::size_t pattern_max)
        -> bool
    {
        if (is_bare_identifier(name))
        {
            return true;
        }
        if (name.empty() || name.size() > pattern_max)
        {
            return false;
        }
        for (const char c : name)
        {
            if (is_regex_special(c) || is_control_char(c))
            {
                return false;
            }
        }
        return chain_separator_of(name) == std::string_view::npos;
    }

    /** @brief 模板查询限定链中的一段：基础名字与可选的规范化模板实参文本。 */
    struct TemplateQuerySegment
    {
        std::string                base;
        std::optional<std::string> args_norm;
    };

    /** @brief 切分后的模板查询形态（无尖括号时 has_args 为假）。 */
    struct TemplateQuerySpec
    {
        std::string                       base_name;
        std::vector<TemplateQuerySegment> segments;
        bool                              has_args = false;
    };

} // namespace cg::cli::detail

namespace
{

    /**
     * @brief 基于词法记号序列一趟切分模板查询限定链与尖括号实参的解析器。
     *
     * @internal 直接消费 `cg::util::cpplex::tokenize` 的视图切片：字面量（含
     *           编码前缀与原始字符串）、C++14 数字分隔符以及 `->` / `<=` /
     *           `<=>` 等多字符运算符均已作为独立记号边界保护；在圆括号外把
     *           嵌套 `>>` 拆为两个 `>` 记号以保证实参规范化写法一致。
     */
    class TemplateQueryParser
    {
    public:
        TemplateQueryParser(
            std::string_view              raw,
            std::vector<std::string_view> tokens)
            : raw_(raw), tokens_(std::move(tokens))
        {
        }

        /** @brief 执行单趟扫描并返回切分后的模板查询结构。 */
        [[nodiscard]]
        auto parse() -> std::optional<cg::cli::detail::TemplateQuerySpec>
        {
            if (tokens_.empty())
            {
                return std::nullopt;
            }
            for (std::size_t i = 0; i < tokens_.size(); ++i)
            {
                if (angle_ == 0 && paren_ == 0 && !args_closed_
                    && i == seg_start_)
                {
                    if (tokens_[i] == "::")
                    {
                        seg_start_ = i + 1;
                        continue;
                    }
                    const std::size_t after_op =
                        skip_operator_tokens(tokens_, i);
                    if (after_op > i)
                    {
                        i = after_op - 1;
                        continue;
                    }
                }
                if (!step_token(i))
                {
                    return std::nullopt;
                }
            }
            if (angle_ != 0 || paren_ != 0)
            {
                return std::nullopt;
            }
            if (seg_start_ < tokens_.size())
            {
                commit_segment(tokens_.size());
            }
            if (segments_.empty())
            {
                return std::nullopt;
            }
            return cg::cli::detail::TemplateQuerySpec{
                .base_name = cg::util::join(bases_, "::"),
                .segments = std::move(segments_),
                .has_args = has_args_};
        }

    private:
        [[nodiscard]]
        auto step_token(std::size_t i) -> bool
        {
            const std::string_view tok = tokens_[i];
            if (angle_ == 0 && paren_ == 0 && tok == "::")
            {
                if (i > seg_start_)
                {
                    commit_segment(i);
                }
                seg_start_ = i + 1;
                return true;
            }
            if (args_closed_)
            {
                return false;
            }
            if (tok == "(" || tok == "[")
            {
                ++paren_;
                if (in_args_)
                {
                    arg_tokens_.push_back(tok);
                }
                return true;
            }
            if (tok == ")" || tok == "]")
            {
                if (paren_ == 0)
                {
                    return false;
                }
                --paren_;
                if (in_args_)
                {
                    arg_tokens_.push_back(tok);
                }
                return true;
            }
            if (paren_ == 0 && tok == "<")
            {
                if (!in_args_)
                {
                    if (i == seg_start_)
                    {
                        return false;
                    }
                    in_args_ = true;
                    base_end_ = i - 1;
                    angle_ = 1;
                    arg_tokens_.clear();
                    return true;
                }
                ++angle_;
                arg_tokens_.push_back(tok);
                return true;
            }
            if (paren_ == 0 && (tok == ">" || tok == ">>"))
            {
                const std::size_t count = tok.size();
                for (std::size_t k = 0; k < count; ++k)
                {
                    if (!in_args_ || angle_ == 0)
                    {
                        return false;
                    }
                    --angle_;
                    if (angle_ == 0)
                    {
                        in_args_ = false;
                        args_closed_ = true;
                    }
                    else
                    {
                        arg_tokens_.push_back(">");
                    }
                }
                return true;
            }
            if (in_args_)
            {
                arg_tokens_.push_back(tok);
            }
            return true;
        }

        void commit_segment(std::size_t seg_end)
        {
            const std::size_t base_last =
                args_closed_ ? base_end_ : seg_end - 1;
            std::string base =
                slice_raw_tokens(raw_, tokens_, seg_start_, base_last);
            bases_.push_back(base);
            if (args_closed_)
            {
                has_args_ = true;
                segments_.push_back(
                    cg::cli::detail::TemplateQuerySegment{
                        .base = std::move(base),
                        .args_norm =
                            cg::util::cpplex::join_tokens(arg_tokens_)});
            }
            else
            {
                segments_.push_back(
                    cg::cli::detail::TemplateQuerySegment{
                        .base = std::move(base),
                        .args_norm = std::nullopt});
            }
            in_args_ = false;
            args_closed_ = false;
            arg_tokens_.clear();
        }

        std::string_view                                   raw_;
        std::vector<std::string_view>                      tokens_;
        std::size_t                                        seg_start_ = 0;
        std::size_t                                        base_end_ = 0;
        std::size_t                                        angle_ = 0;
        std::size_t                                        paren_ = 0;
        bool                                               in_args_ = false;
        bool                                               args_closed_ = false;
        bool                                               has_args_ = false;
        std::vector<std::string_view>                      arg_tokens_;
        std::vector<std::string>                           bases_;
        std::vector<cg::cli::detail::TemplateQuerySegment> segments_;
    };

} // namespace

export namespace cg::cli::detail
{

    /**
     * @brief 把可能携带模板实参的符号查询按深度为零的尖括号与双冒号切开。
     *
     * 剥离每段深度为零的 `<...>` 拼回主模板查询名 `base_name`，并对实参内容
     * 用词法记号序列做空白无关的规范化。尖括号不配平时返回空。
     *
     * @param raw 用户输入的符号查询或实例打印写法。
     * @return 切分结果；括号不平衡或语法非法时返回空。
     */
    [[nodiscard]]
    auto split_template_query(std::string_view raw)
        -> std::optional<TemplateQuerySpec>
    {
        TemplateQueryParser parser{raw, cg::util::cpplex::tokenize(raw)};
        return parser.parse();
    }

    /**
     * @brief 判断已切分的模板实参查询是否匹配某个已知实例的打印写法。
     *
     * 允许查询写成实例全限定名的尾部后缀（如 `blend< int >` 匹配
     * `ns::blend<int>`、`Box<int>::get` 匹配 `ns::Box<int>::get`），每段
     * 实参按词法记号规范化后精确比对。
     */
    [[nodiscard]]
    auto match_template_instance(
        const TemplateQuerySpec& query,
        std::string_view         inst_display) -> bool
    {
        const auto inst = split_template_query(inst_display);
        if (!inst.has_value() || query.segments.size() > inst->segments.size())
        {
            return false;
        }
        const std::size_t offset =
            inst->segments.size() - query.segments.size();
        for (std::size_t i = 0; i < query.segments.size(); ++i)
        {
            const TemplateQuerySegment& q = query.segments[i];
            const TemplateQuerySegment& d = inst->segments[offset + i];
            if (q.base != d.base)
            {
                return false;
            }
            if (q.args_norm.has_value())
            {
                if (!d.args_norm.has_value() || *q.args_norm != *d.args_norm)
                {
                    return false;
                }
            }
        }
        return true;
    }

} // namespace cg::cli::detail
