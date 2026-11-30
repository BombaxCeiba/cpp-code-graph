/**
 * @module cg.extract.visitor.common
 *
 * @brief 抽取走查器家族的公共辅助：抽取选项 ExtractOptions，以及细节命名空间里
 *        被各层走查器共用的自由函数（游标种类、路径根与拼写、名字与作用域、
 *        constexpr 文本判据、延迟解析元数据、别名目标判据）与走查上下文。
 */
export module cg.extract.visitor.common;

import std;
import cg.util;
import cg.clang;
import cg.extract.model;

export namespace cg::extract
{

    /**
     * @brief 抽取选项。
     *
     * @internal
     * roots（规范化绝对路径）：文件在其下即算项目代码。编译数据库加载器
     * 的根过滤器用相同的段边界语义；这些根归图构建器所有，抽取只是接收
     * 它们。
     *
     * spellings：当前编译数据库自己使用的目录拼写（每个 main 文件的祖先
     * 目录，加运行的根）：身份路径在磁盘大小写规范化之后锚回这些拼写，
     * 因此统一重拼写的数据库保持其拼写（大小写漂移契约），而同一数据库
     * 内部的混合拼写坍缩到数据库自己的拼写（见下方 anchored_at_spelling）。
     * 最长前缀优先。
     */
    struct ExtractOptions
    {
        std::vector<std::string> roots;
        std::vector<std::string> spellings;
    };

    namespace detail
    {

        /**
         * @internal
         * cg.clang 再导出的全局作用域 C 名字经 import 可达，但不是那里的命名
         * 空间成员；从全局作用域取别名（模块调研探针 m2 的测试在本工具链上
         * 证得此形态）。
         */
        using ::CXCursor;
        using ::CXCursorKind;

        [[nodiscard]]
        inline auto is_record_kind(CXCursorKind k) -> bool
        {
            switch (k)
            {
            case CXCursor_ClassDecl:
            case CXCursor_StructDecl:
            case CXCursor_UnionDecl:
            case CXCursor_ClassTemplate:
            case CXCursor_ClassTemplatePartialSpecialization:
                return true;
            default:
                return false;
            }
        }

        /**
         * @brief 作用域链种类：记录加枚举（枚举常量经其枚举进入作用域；枚举
         *        不是合法的 extends 目标，因此不在 is_record_kind 里）。
         */
        [[nodiscard]]
        inline auto is_scope_kind(CXCursorKind k) -> bool
        {
            return is_record_kind(k) || k == CXCursor_EnumDecl;
        }

        [[nodiscard]]
        inline auto is_template_param_kind(CXCursorKind k) -> bool
        {
            switch (k)
            {
            case CXCursor_TemplateTypeParameter:
            case CXCursor_NonTypeTemplateParameter:
            case CXCursor_TemplateTemplateParameter:
                return true;
            default:
                return false;
            }
        }

        /** @brief 路径段边界的根测试（与 cg.clang.compile_db 同语义）。 */
        [[nodiscard]]
        inline auto under_roots(
            const std::string&    file,
            const ExtractOptions& opt) -> bool
        {
            if (file.empty())
            {
                return false;
            }
            for (const std::string& root : opt.roots)
            {
                if (root.empty())
                {
                    continue;
                }
                if (file == root)
                {
                    return true;
                }
                if (file.starts_with(root)
                    && (root.back() == '/' || file[root.size()] == '/'))
                {
                    return true;
                }
            }
            return false;
        }

        /** @brief 两字符在 ASCII
         * 大小写映射下折叠是否相等（与图构建器的文件身份用同一折叠）。 */
        [[nodiscard]]
        inline auto fold_eq(char a, char b) -> bool
        {
            return a == b
                   || cg::util::ascii_lower_char(a)
                          == cg::util::ascii_lower_char(b);
        }

        /**
         * @brief 用当前编译数据库自己的拼写，重写磁盘规范化路径的最长匹配
         *        已授前缀。
         *
         * @internal
         * 两个契约共享这一接缝：-I 拼写与文件字段（或磁盘）不一致的编译数据
         * 库，坍缩到每文件一个身份（unique key 内嵌路径，一个文件的两种拼写
         * 会铸造出重复子图）；统一重拼写的数据库则保持其自己的拼写（大小写
         * 漂移契约）——数据库 main 文件目录正是统一重拼写
         * 改写的东西，恢复它们让两者兼得。数据库从未授过的拼写（系统路径、
         * 纯头文件目录）保持磁盘大小写。
         *
         * 段边界判定与 under_roots 同规则：已授前缀是整个路径、以分隔符结尾、
         * 或其后一个字符是分隔符。
         */
        [[nodiscard]]
        inline auto anchored_at_spelling(
            std::string           canonical,
            const ExtractOptions& opt) -> std::string
        {
            for (const std::string& taught : opt.spellings)
            {
                if (taught.empty() || canonical.size() < taught.size())
                {
                    continue;
                }
                bool under = true;
                for (std::size_t i = 0; i < taught.size() && under; ++i)
                {
                    under = fold_eq(taught[i], canonical[i]);
                }
                if (under
                    && (canonical.size() == taught.size()
                        || taught.back() == '/'
                        || canonical[taught.size()] == '/'))
                {
                    canonical.replace(0, taught.size(), taught);
                    return canonical;
                }
            }
            return canonical;
        }

        /**
         * @brief 一个游标位置的身份：折叠点段、每段重写为其磁盘大小写、再
         *        恢复最长的数据库已授前缀。
         *
         * @internal
         * 纯函数；Walker 按原始拼写缓存走查结果，磁盘探测缓存是调用方持有的
         * PathCaseCache（每工人一个）。
         */
        [[nodiscard]]
        inline auto normalized(
            const cg::clang::SourceLocation& loc,
            const ExtractOptions&            opt,
            cg::util::PathCaseCache&         case_cache) -> std::string
        {
            return anchored_at_spelling(
                case_cache.canonical_case_spelling(
                    cg::util::collapse_dot_segments(loc.file)),
                opt);
        }

        /**
         * @brief 游标的命名空间路径：仅语义父命名空间，最外层在前
         *        （"app::inner"）。链上的记录与枚举被跳过（成员的命名空间是
         *        其包围记录的命名空间）。匿名命名空间不贡献内容。
         */
        [[nodiscard]]
        inline auto ns_path_of(const CXCursor& c) -> std::string
        {
            std::vector<std::string> parts;
            CXCursor                 p = cg::clang::semantic_parent(c);
            while (!cg::clang::is_null(p))
            {
                const CXCursorKind pk = cg::clang::kind(p);
                if (pk == CXCursor_Namespace)
                {
                    const std::string name = cg::clang::spelling(p);
                    if (!name.empty())
                    {
                        parts.push_back(name);
                    }
                }
                else if (!is_scope_kind(pk))
                {
                    break; // 函数局部作用域终止上行
                }
                p = cg::clang::semantic_parent(p);
            }
            std::ranges::reverse(parts);
            return cg::util::join(parts, "::");
        }

        /**
         * @brief 直接声明在 `c` 上的模板参数名（仅直接子游标：扫描回调从不
         *        下潜）。
         */
        [[nodiscard]]
        inline auto template_params_of(const CXCursor& c)
            -> std::vector<std::string>
        {
            std::vector<std::string> out;
            cg::clang::children(
                c,
                [&](const CXCursor& ch)
                {
                    if (is_template_param_kind(cg::clang::kind(ch)))
                    {
                        out.push_back(cg::clang::spelling(ch));
                    }
                    return false; // 仅直接子游标
                });
            return out;
        }

        /**
         * @brief 把模板实参拼写里的 "type-parameter-`<depth>`-`<index>`" 换回
         *        声明的模板参数名（按深度取下标；深度越界的记号原样保留）。
         */
        [[nodiscard]]
        inline auto substitute_type_parameter(
            std::string                     arg,
            const std::vector<std::string>& params) -> std::string
        {
            for (std::size_t pos = arg.find("type-parameter-");
                 pos != std::string::npos;
                 pos = arg.find("type-parameter-", pos))
            {
                const std::size_t num_start = pos + 15;
                std::size_t       num_end = num_start;
                while (num_end < arg.size() && arg[num_end] >= '0'
                       && arg[num_end] <= '9')
                {
                    ++num_end;
                }
                if (num_end < arg.size() && arg[num_end] == '-')
                {
                    const auto depth = static_cast<unsigned>(
                        std::atoi(arg.c_str() + num_start));
                    std::size_t end = num_end + 1;
                    while (end < arg.size() && arg[end] >= '0'
                           && arg[end] <= '9')
                    {
                        ++end;
                    }
                    if (depth < params.size())
                    {
                        arg.replace(pos, end - pos, params[depth]);
                    }
                    else
                    {
                        pos = end;
                    }
                }
                else
                {
                    pos = num_start;
                }
            }
            return arg;
        }

        /**
         * @brief 特化游标的显示名：libclang 的拼写对偏特化丢弃 "`<...>`" 实参
         *        （只返回 "Box"），因此实参从模板实参 C API 重新接上。空白被
         *        剥除以保持跨打印机细节级别的稳定性。
         *
         * @internal
         * clang 把依赖实参打印为
         * "type-parameter-`<decl>`-`<index>`"；按声明的参数
         * 名（"T"）重新接上。该 token 形如
         * "type-parameter-`<depth>`-`<index>`"，在第二个数字之后结束、先于任何
         * 尾部修饰（*、&、const……）——那些属于实参而非名字。
         */
        [[nodiscard]]
        inline auto specialization_name(
            const CXCursor&    c,
            const std::string& spelling) -> std::string
        {
            const int argc = cg::clang::num_template_arguments(c);
            if (argc <= 0)
            {
                return spelling;
            }
            const std::vector<std::string> params = template_params_of(c);
            std::string                    out = spelling;
            out += '<';
            for (int i = 0; i < argc; ++i)
            {
                out += substitute_type_parameter(
                    cg::clang::template_argument_type_spelling(c, i),
                    params);
            }
            out += '>';
            std::erase_if(
                out,
                [](char ch) { return ch == ' ' || ch == '	'; });
            return out;
        }

        /**
         * @brief 声明游标的显示名：就是拼写，唯独模板特化重新接上 "`<...>`"
         * 实参。
         *
         * @internal
         * 一切构建名字或 scope 组件的路径都经过它，让记录节点与其成员的
         * scope 保持一致（"shape::Box<T*>::get"）。拼名覆盖两类特化形态：显式
         * 偏特化（ClassTemplatePartialSpecialization）与特化实例 decl（显式全
         * 特化/隐式实例化的 StructDecl 系——spelling 是裸模板名，实参可取才
         * 拼）。主模板本体（ClassTemplate）的实参列表是声明形参不是实参，
         * 不进此分支，既有键零变化。
         */
        [[nodiscard]]
        inline auto display_name_of(const CXCursor& c) -> std::string
        {
            std::string        spelling = cg::clang::spelling(c);
            const CXCursorKind k = cg::clang::kind(c);
            if (k == CXCursor_ClassTemplatePartialSpecialization)
            {
                return specialization_name(c, spelling);
            }
            if ((k == CXCursor_StructDecl || k == CXCursor_ClassDecl
                 || k == CXCursor_UnionDecl)
                && cg::clang::num_template_arguments(c) > 0
                && spelling.find('<') == std::string::npos)
            {
                return specialization_name(c, spelling);
            }
            return spelling;
        }

        /**
         * @brief 特化 decl 的实参列表是否含模板形参引用（依赖形态基类判据）。
         *
         * @internal
         * 实参的原始 spelling 含 "type-parameter-`<d>`-`<i>`"（canonical
         * 形态）——
         * 与派发管线的零误报判据同源。此形态无从对齐到具体实例符号，extends
         * 指主模板本尊 + is_template_base 标注（探针定论）。
         */
        [[nodiscard]]
        inline auto has_dependent_template_argument(const CXCursor& c) -> bool
        {
            for (const std::string& arg : template_params_of(c))
            {
                if (arg.find("type-parameter-") != std::string::npos)
                {
                    return true;
                }
            }
            return false;
        }

        /**
         * @brief 游标的 scope：命名空间路径加包围记录名（"ns"、
         *        "render::Canvas"、"shape::Box<T*>"）。从语义父推导，因此对
         *        类外定义同样正确。
         */
        [[nodiscard]]
        inline auto scope_of(const CXCursor& c) -> std::string
        {
            std::vector<std::string> parts;
            CXCursor                 p = cg::clang::semantic_parent(c);
            while (!cg::clang::is_null(p))
            {
                const CXCursorKind k = cg::clang::kind(p);
                if (k == CXCursor_Namespace)
                {
                    const std::string name = cg::clang::spelling(p);
                    if (!name.empty())
                    {
                        parts.push_back(name);
                    }
                }
                else if (is_scope_kind(k))
                {
                    parts.push_back(display_name_of(p));
                }
                else
                {
                    break;
                }
                p = cg::clang::semantic_parent(p);
            }
            std::ranges::reverse(parts);
            return cg::util::join(parts, "::");
        }

        /** @brief 游标的包围记录名（语义父不是记录时为 ''）。 */
        [[nodiscard]]
        inline auto parent_record_name(const CXCursor& c) -> std::string
        {
            const CXCursor p = cg::clang::semantic_parent(c);
            if (cg::clang::is_null(p) || !is_scope_kind(cg::clang::kind(p)))
            {
                return {};
            }
            return display_name_of(p);
        }

        /**
         * @brief 字符串/字符字面量剥除扫描器。
         *
         * @internal 文本判据的多个扫描循环共用同一套转义与闭合语义：
         *           反斜杠吞掉字面量内的下一字符；引号按种类开启/闭合
         *           对应字面量（字符串内的单引号、字符字面量内的双引
         *           号都是普通内容）。字面量内的字符对宿主扫描不可见，
         *           宿主先判 inside() 再把字面量内字符交给 consume()。
         */
        struct LiteralScan
        {
            bool str = false; // 处于字符串字面量内
            bool chr = false; // 处于字符字面量内
            bool esc = false; // 前一字符是字面量内的转义反斜杠

            /** @brief 是否处于任一字面量内。 */
            [[nodiscard]]
            auto inside() const -> bool
            {
                return str || chr;
            }

            /** @brief 字面量内的字符消费（前置条件 inside()）。 */
            auto consume(char ch) -> void
            {
                if (esc)
                {
                    esc = false;
                }
                else if (ch == '\\')
                {
                    esc = true;
                }
                else if (str && ch == '"')
                {
                    str = false;
                }
                else if (chr && ch == '\'')
                {
                    chr = false;
                }
            }

            /**
             * @brief 字面量外的开引号：ch 为引号则开启对应字面量并
             *        返回 true。
             *
             * @internal 宿主扫描在开引号字符上自行收口（词边界判定
             *           等），再调这里；非引号字符返回 false、状态
             *           不动。
             */
            auto open(char ch) -> bool
            {
                if (ch == '"')
                {
                    str = true;
                    return true;
                }
                if (ch == '\'')
                {
                    chr = true;
                    return true;
                }
                return false;
            }
        };

        /** @brief 一个词是否 constexpr 或 consteval 说明符。 */
        [[nodiscard]]
        inline auto is_constexpr_word(const std::string& word) -> bool
        {
            return word == "constexpr" || word == "consteval";
        }

        /**
         * @brief 说明符文本扫描的分词状态：拼到一半的词，以及"上一个收尾的词是
         *        requires"的一次性标记。
         */
        struct SpecifierWords
        {
            std::string word;
            bool        after_requires = false;

            /**
             * @brief 词边界收口：当前词是说明符则真；是 requires 词则开启一次性
             *        跳过语境。收尾后清空词缓冲。
             */
            auto close_word() -> bool
            {
                if (is_constexpr_word(word))
                {
                    return true;
                }
                if (word == "requires")
                {
                    after_requires = true;
                }
                word.clear();
                return false;
            }
        };

        /**
         * @brief constexpr 检测：AST 重打印文本的声明头里找说明符。
         *
         * @internal
         * 本 libclang 构建没有 clang_Cursor_isConstexpr 谓词（类型限定符、
         * 存储类、求值结果族都与说明符正交），只能看文本——但看的必须是
         * 编译器重建的文本（clang_getCursorPrettyPrinted），不是源文件
         * 原文：打印走语义树，宏已展开。旧的前缀直读源文本判据有两个实
         * 测缺陷——说明符由宏生成（#define CX constexpr）时前缀里只有宏
         * 别名，漏报；名字由宏生成时前缀区间不可信，旧回退把整声明
         * extent 词法化，函数体内的 constexpr 局部量污染判定，非
         * constexpr 函数误报。
         *
         * 三道精化缺一不可：先剥字符串/字符字面量（字面量内容恰含
         * "constexpr" 字样不是说明符），再把说明符之前的两类花括号组按
         * 配对整组跳过（见下），最后截到函数体起点（函数定义的打印含
         * 整个函数体——体内局部量的声明头不得污染本符号；分号是纯声明
         * 尾的等价截断点）。词匹配按标识符边界分词（is_constexpr_x 之类
         * 的标识符不命中）。单遍扫描、零中间拷贝，也彻底不经
         * clang_tokenize——它每次调用都从文件顶部重新词法化，对多定义
         * 文件是平方级（一个 SWIG 生成的翻译单元曾把 68 秒访问时间的
         * 99% 花在 6.6 千次这样的扫描上）。
         *
         * 说明符之前的两类花括号不是函数体，按语境配对跳过：requires
         * 词之后的首个花括号组是复合要求的体（`requires requires
         * { ... }` 的体在说明符之前，stdexec 生态 asioexec/
         * completion_token.hpp 的 query/prefer/require/dispatch/post/
         * defer 六处为实测同型形态）；尖括号深度大于零（模板形参表）内
         * 的花括号组是类类型非类型模板参数的花括号默认值
         * （`T V = T{}`）。跳过标记一次性——下一个花括号回到截断语义；
         * 组内字符串照剥、嵌套花括号计数。尖括号计数在运算符名
         * （operator<、operator<<）上会失衡，失衡的退化方向只是"函数体
         * 被整组跳过"：配对跳过不读组内内容，体内局部量同样不可见，
         * 误配至多漏报、不产生体内污染误报。
         *
         * 例外分支——显式 defaulted 成员：打印器对 "= default" 分支结构
         * 性丢弃 constexpr 说明符（各 PrintingPolicy 开关下均如此；
         * "= delete" 与常规函数保留），打印头判据对
         * `constexpr f() = default` 形态漏报。defaulted 声明的说明符
         * 只能回到源文本前缀直读（文件缓冲字节扫描，零 tokenize，无
         * 病态面；词匹配前剥注释与字符串/字符字面量——前缀起点含前导
         * 属性，属性实参字符串恰含说明符本词不是说明符）。前缀不可得
         * （宏生成的 defaulted）按未写处理——已披露的漏报盲区，不得引
         * tokenize 回退（病态面拆除是本判据的核心收益）。另一已披露
         * 残余盲区：打印器对属性实参里带转义引号的字符串会丢转义
         * （"a\"constexpr\"b" 打印成 "a"constexpr"b"，字符串边界在打印
         * 层已坏）——文本判据的固有税，语料零命中。
         */
        [[nodiscard]]
        inline auto is_constexpr_decl(const CXCursor& c) -> bool
        {
            const std::string printed = cg::clang::pretty_printed_decl(c);
            const std::size_t size = printed.size();
            LiteralScan       lit;
            // 说明符之前的两类花括号语境：requires 词之后的首个花括号组
            // 是复合要求的体；尖括号深度大于零（模板形参表）内的花括号
            // 组是类类型 NTTP 的花括号默认值。两者都不是函数体。
            int            angle_depth = 0;
            SpecifierWords words;
            std::size_t    i = 0;
            while (i < size)
            {
                const char ch = printed[i];
                if (lit.inside())
                {
                    lit.consume(ch);
                    ++i;
                    continue;
                }
                if (ch == '"' || ch == '\'')
                {
                    if (words.close_word())
                    {
                        return true;
                    }
                    lit.open(ch);
                    ++i;
                    continue;
                }
                if (ch == '{')
                {
                    if (!words.after_requires && angle_depth == 0)
                    {
                        break; // 函数体起点：截断
                    }
                    if (words.close_word())
                    {
                        return true;
                    }
                    // requirement 体 / 花括号默认值：配对整组跳过（组内
                    // 字符串照剥、嵌套花括号计数；组不闭合按截断处理）。
                    int         depth = 1;
                    LiteralScan group_lit;
                    while (++i < size)
                    {
                        const char g = printed[i];
                        if (group_lit.inside())
                        {
                            group_lit.consume(g);
                            continue;
                        }
                        if (group_lit.open(g))
                        {
                            continue;
                        }
                        if (g == '{')
                        {
                            ++depth;
                        }
                        else if (g == '}' && --depth == 0)
                        {
                            break;
                        }
                    }
                    words.after_requires = false;
                    words.word.clear();
                    ++i;
                    continue;
                }
                if (ch == ';')
                {
                    break;
                }
                if (ch == '<')
                {
                    if (words.close_word())
                    {
                        return true;
                    }
                    ++angle_depth;
                    ++i;
                    continue;
                }
                if (ch == '>')
                {
                    if (words.close_word())
                    {
                        return true;
                    }
                    if (angle_depth > 0)
                    {
                        --angle_depth;
                    }
                    ++i;
                    continue;
                }
                const bool ident = (ch >= 'a' && ch <= 'z')
                                   || (ch >= 'A' && ch <= 'Z')
                                   || (ch >= '0' && ch <= '9') || ch == '_';
                if (ident)
                {
                    words.word.push_back(ch);
                }
                else if (words.close_word())
                {
                    return true;
                }
                ++i;
            }
            if (is_constexpr_word(words.word))
            {
                return true;
            }
            if (!cg::clang::is_defaulted_method(c))
            {
                return false;
            }
            // defaulted 打印丢说明符：回到源前缀直读（词匹配前剥注释与
            // 字符串/字符字面量）。
            const std::optional<std::string> prefix =
                cg::clang::specifier_prefix_text(c);
            if (!prefix.has_value())
            {
                return false;
            }
            bool        line_comment = false;
            bool        block_comment = false;
            LiteralScan prefix_lit;
            std::string prefix_word;
            for (std::size_t j = 0; j < prefix->size(); ++j)
            {
                const char ch = (*prefix)[j];
                if (prefix_lit.inside())
                {
                    prefix_lit.consume(ch);
                    continue;
                }
                if (line_comment)
                {
                    if (ch == '\n')
                    {
                        line_comment = false;
                    }
                    continue;
                }
                if (block_comment)
                {
                    if (ch == '*' && j + 1 < prefix->size()
                        && (*prefix)[j + 1] == '/')
                    {
                        block_comment = false;
                        ++j;
                    }
                    continue;
                }
                if (ch == '/' && j + 1 < prefix->size())
                {
                    if ((*prefix)[j + 1] == '/')
                    {
                        line_comment = true;
                        ++j;
                        continue;
                    }
                    if ((*prefix)[j + 1] == '*')
                    {
                        block_comment = true;
                        ++j;
                        continue;
                    }
                }
                if (ch == '"' || ch == '\'')
                {
                    if (is_constexpr_word(prefix_word))
                    {
                        return true;
                    }
                    prefix_word.clear();
                    prefix_lit.open(ch);
                    continue;
                }
                const bool ident = (ch >= 'a' && ch <= 'z')
                                   || (ch >= 'A' && ch <= 'Z')
                                   || (ch >= '0' && ch <= '9') || ch == '_';
                if (ident)
                {
                    prefix_word.push_back(ch);
                }
                else if (is_constexpr_word(prefix_word))
                {
                    return true;
                }
                else
                {
                    prefix_word.clear();
                }
            }
            return is_constexpr_word(prefix_word);
        }

        /**
         * @brief 函数形游标（定义、声明或模板模式——三者携带同一签名）的
         *        延迟解析元数据。
         */
        [[nodiscard]]
        inline auto callee_meta(const CXCursor& fn) -> CalleeMeta
        {
            CalleeMeta m;
            m.name = cg::clang::spelling(fn);
            m.ns = ns_path_of(fn);
            m.parent = parent_record_name(fn);
            m.sig_hash = sig_hash_of(cg::clang::arg_type_spellings(fn));
            m.const_method = cg::clang::is_const_method(fn);
            m.kind = m.parent.empty() ? SymKind::Function : SymKind::Method;
            return m;
        }

        /**
         * @brief 对永远不可能是项目符号的别名的目标返回 true：内建类型拼写
         *        （"double"、"unsigned long long"）与标准命名空间。
         *
         * @internal 多词内建按 token 覆盖（"unsigned long long" 命中
         * "unsigned" token）。
         */
        [[nodiscard]]
        inline auto is_external_alias_target(std::string_view target) -> bool
        {
            if (target.starts_with("std::"))
            {
                return true;
            }
            if (target.find("::") != std::string_view::npos)
            {
                return false; // 限定在别处：交给解析裁决
            }
            static constexpr std::string_view BUILTINS[] = {
                "void",
                "bool",
                "char",
                "wchar_t",
                "char8_t",
                "char16_t",
                "char32_t",
                "int",
                "long",
                "short",
                "float",
                "double",
                "signed",
                "unsigned",
                "auto",
                "_Bool"};
            for (const std::string_view word : cg::util::split(target, ' '))
            {
                for (const std::string_view builtin : BUILTINS)
                {
                    if (word == builtin)
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        /**
         * @brief 走查上下文：树形知道而游标不知道的两个事实——哪个记录拥有
         *        当前子树（基说明符需要；访问记录的子游标时 ctx 已设好）、
         *        哪个函数拥有它（调用点需要；访问函数体时设置）。
         */
        struct Ctx
        {
            std::string parent_key; // 包围记录的 unique_key（无则 ''）
            std::string fn_key;     // 包围函数的 unique_key（无则 ''）
        };
    } // namespace detail

} // namespace cg::extract
