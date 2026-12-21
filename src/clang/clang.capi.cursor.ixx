module;
#include <clang-c/Index.h> // 第三方头文件，仅限全局模块片段

/**
 * @module cg.clang.capi.cursor
 *
 * @brief 游标查询域：kind/拼写/判定小函数群、参数与覆写链、token
 * 拼写与说明符前缀（含 token 卫生闸）。
 */
export module cg.clang.capi.cursor;

import std;
import cg.clang.loader;
import cg.util; // 伞形模块；此处用的是 cg.util.guard（崩溃防护）
import cg.clang.capi.api;
import cg.clang.capi.model;

export {
    using ::CX_BinaryOperatorKind;
    using ::CXCursor;
    using ::CXCursorKind;
}

export namespace cg::clang
{

    /**
     * @name 游标门面
     * 基于 const CXCursor& 的自由函数；cg.extract 绝不直接调 clang_*
     * 函数。
     */
    /** @{ */
    [[nodiscard]]
    auto kind(const CXCursor& c) noexcept -> CXCursorKind
    {
        return detail::api().clang_getCursorKind(c);
    }

    [[nodiscard]]
    auto kind_spelling(CXCursorKind k) -> std::string
    {
        return Str{detail::api().clang_getCursorKindSpelling(k)}.std_str();
    }

    /**
     * @brief 游标种类是否为记录：类、结构体、联合、类模板及其偏特化。
     *
     * @internal 纯种类查表，不触碰引擎接口；作用域链拼接与记录成员归属
     *           判定共用。
     */
    [[nodiscard]]
    inline auto is_record_kind(CXCursorKind k) noexcept -> bool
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
    inline auto is_scope_kind(CXCursorKind k) noexcept -> bool
    {
        return is_record_kind(k) || k == CXCursor_EnumDecl;
    }

    /**
     * @brief 游标种类是否为类型别名或枚举声明。
     *
     * @internal 类型别名能指到的三种声明（记录、枚举、别名）里，走查器
     *           登记时名字取拼写的两种；记录那一种的名字口径不同。
     */
    [[nodiscard]]
    inline auto is_alias_or_enum_kind(CXCursorKind k) noexcept -> bool
    {
        return k == CXCursor_TypedefDecl || k == CXCursor_TypeAliasDecl
               || k == CXCursor_EnumDecl;
    }

    /**
     * @brief 游标种类是否为嵌套可调用声明（普通函数、成员函数、构造、析构与
     *        函数模板）。
     *
     * @internal 抽取层与分析层遍历模板实例体时据此截断嵌套局部类方法等独立
     *           函数体，防止内层调用被错误归属到外层主模板。
     */
    [[nodiscard]]
    inline auto is_callable_decl_kind(CXCursorKind k) noexcept -> bool
    {
        return k == CXCursor_FunctionDecl || k == CXCursor_CXXMethod
               || k == CXCursor_Constructor || k == CXCursor_Destructor
               || k == CXCursor_FunctionTemplate;
    }

    [[nodiscard]]
    auto spelling(const CXCursor& c) -> std::string
    {
        return Str{detail::api().clang_getCursorSpelling(c)}.std_str();
    }

    [[nodiscard]]
    auto display_name(const CXCursor& c) -> std::string
    {
        return Str{detail::api().clang_getCursorDisplayName(c)}.std_str();
    }

    [[nodiscard]]
    auto is_definition(const CXCursor& c) noexcept -> bool
    {
        return detail::api().clang_isCursorDefinition(c) != 0;
    }

    [[nodiscard]]
    auto is_const_method(const CXCursor& c) noexcept -> bool
    {
        return detail::api().clang_CXXMethod_isConst(c) != 0;
    }

    [[nodiscard]]
    auto is_virtual_method(const CXCursor& c) noexcept -> bool
    {
        return detail::api().clang_CXXMethod_isVirtual(c) != 0;
    }

    [[nodiscard]]
    auto is_pure_virtual(const CXCursor& c) noexcept -> bool
    {
        return detail::api().clang_CXXMethod_isPureVirtual(c) != 0;
    }

    [[nodiscard]]
    auto is_static_method(const CXCursor& c) noexcept -> bool
    {
        return detail::api().clang_CXXMethod_isStatic(c) != 0;
    }

    /**
     * @brief 显式默认（"= default"）成员。
     *
     * @internal clang 逐 TU 惰性补全类内默认定义，故仅
     * clang_isCursorDefinition 会漏掉只包含头文件的 TU 中的它们。
     */
    [[nodiscard]]
    auto is_defaulted_method(const CXCursor& c) noexcept -> bool
    {
        return detail::api().clang_CXXMethod_isDefaulted(c) != 0;
    }

    [[nodiscard]]
    auto is_destructor(const CXCursor& c) noexcept -> bool
    {
        return detail::api().clang_getCursorKind(c) == CXCursor_Destructor;
    }

    /** @brief 成员/基说明符游标的访问性（其他游标为 Invalid）。 */
    [[nodiscard]]
    auto access_of(const CXCursor& c) noexcept -> Access
    {
        return static_cast<Access>(
            detail::api().clang_getCXXAccessSpecifier(c));
    }

    /**
     * @brief CXXBaseSpecifier 游标的虚基位。
     *
     * @internal C API 仅部分绑定提供；此处一次调用即得——非基游标静默
     * 降级返回 false。
     */
    [[nodiscard]]
    auto is_virtual_base(const CXCursor& c) noexcept -> bool
    {
        return detail::api().clang_isVirtualBase(c) != 0;
    }

    /**
     * @brief c 所指（或所声明）实体的定义游标；本翻译单元内不可达任何
     * 定义时为空游标。
     */
    [[nodiscard]]
    auto definition_of(const CXCursor& c) noexcept -> CXCursor
    {
        return detail::api().clang_getCursorDefinition(c);
    }

    /**
     * @brief 两游标是否同一实体（逐字段等价比较）。
     *
     * @internal clang_equalCursors 是 dllimport 符号（本模块不链接导入库，
     * 动态加载其余 API），等价的字段比较：kind/xdata/data 三元组相等即同
     * 一游标（clang-c/Index.h 的官方实现语义）。
     */
    [[nodiscard]]
    inline auto equal_cursors(const CXCursor& a, const CXCursor& b) noexcept
        -> bool
    {
        if (a.kind != b.kind || a.xdata != b.xdata)
        {
            return false;
        }
        for (int i = 0; i < 3; ++i)
        {
            if (a.data[i] != b.data[i])
            {
                return false;
            }
        }
        return true;
    }

    /**
     * @brief 空游标判定：C API 的 null 与值初始化的空游标都视为空。
     *
     * @internal `clang_Cursor_isNull` 只认 `clang_getNullCursor()` 给回的
     * 那一种游标（种类 `CXCursor_InvalidFile`，编号 70）。值初始化的
     * `CXCursor{}` 其 `kind == 0`（不是任何有效游标种类），只看 C API
     * 的判定会把它当成非空，analysis.collect 的 `referenced_callable` 对
     * VarDecl/FieldDecl 返回的空游标就会被认为是真实声明；kind==0 在
     * libclang 中永远不是有效游标，所以本函数把种类 0 一起接受。
     * `CXCursor_NoDeclFound`（种类 71，引擎回答“问不到这样的声明”时给
     * 回的那种）同样不在 `clang_Cursor_isNull` 认的范围里，本函数也把
     * 它当作非空：它不是空游标，而是一个明确的“没有”，调用方要把
     * “问不到”当成取不到来处理时得另看游标种类。
     */
    [[nodiscard]]
    auto is_null(const CXCursor& c) noexcept -> bool
    {
        return c.kind == 0 || detail::api().clang_Cursor_isNull(c) != 0;
    }

    /**
     * @brief 函数型游标的参数类型显示拼写（按序）。
     *
     * 仅用于界面与输出展示，不参与签名身份哈希（签名身份用
     * cg::clang::arg_type_skeletons）。非函数游标与无参函数都返回空；
     * 调用方无法仅凭返回值区分这两种情形（用游标 kind 判断）。
     *
     * @internal clang_getNumArgTypes 对一切非函数类型（记录、依赖/未解析
     * 类型、null 类型）回答 -1，而把 size_t 重解释的 -1 拿去 reserve 会
     * 抛 std::length_error——reserve 前先防护。
     */
    [[nodiscard]]
    auto arg_type_spellings(const CXCursor& c) -> std::vector<std::string>
    {
        const CXType             t = detail::api().clang_getCursorType(c);
        const int                n = detail::api().clang_getNumArgTypes(t);
        std::vector<std::string> out;
        if (n > 0)
        {
            out.reserve(static_cast<std::size_t>(n));
        }
        for (int i = 0; i < n; ++i)
        {
            out.push_back(
                Str{detail::api().clang_getTypeSpelling(
                        detail::api().clang_getArgType(t, i))}
                    .std_str());
        }
        return out;
    }

    namespace detail
    {

        /**
         * @brief 拥有引擎交出的覆写方法游标数组：析构时交还给引擎。
         *
         * @internal
         * 引擎把整条覆写链放进一个交由调用方持有的数组，读完后要整体交
         * 还。数组指针由带删除器的拥有型指针持有，交还调用只出现在删除器
         * 的函数体里。数组只在取用它的那个函数里读一遍，所以不移动也不
         * 拷贝。引擎没有给出数组（非虚函数、没有基声明）时对象为空，不
         * 发生交还。
         */
        class OverriddenCursors
        {
        public:
            OverriddenCursors(const OverriddenCursors&) = delete;
            auto operator=(const OverriddenCursors&)
                -> OverriddenCursors& = delete;
            OverriddenCursors(OverriddenCursors&&) = delete;
            auto operator=(OverriddenCursors&&) -> OverriddenCursors& = delete;

            /** @brief 取 c 覆写的方法游标数组并持有。 */
            [[nodiscard]]
            static auto of(const CXCursor& c) -> OverriddenCursors
            {
                Owner    cursors;
                unsigned count = 0;
                api().clang_getOverriddenCursors(
                    c,
                    cursors.release_and_get_address_of(),
                    &count);
                return OverriddenCursors{std::move(cursors), count};
            }

            /** @brief 数组里的游标个数。 */
            [[nodiscard]]
            auto size() const noexcept -> std::size_t
            {
                return count_;
            }

            /** @brief 第 index 个游标；index 必须小于 size()。 */
            [[nodiscard]]
            auto operator[](std::size_t index) const noexcept -> const CXCursor&
            {
                return cursors_.get()[index];
            }

        private:
            /** @brief 覆写方法游标数组的删除器；交还调用只在这一处出现。 */
            struct Deleter
            {
                auto operator()(CXCursor* cursors) const noexcept -> void
                {
                    api().clang_disposeOverriddenCursors(cursors);
                }
            };

            /** @brief 游标数组的拥有者。 */
            using Owner = cg::util::handle::OwnedPtr<CXCursor, Deleter>;

            /** @brief 接管引擎交出的数组与它的游标个数。 */
            OverriddenCursors(Owner cursors, unsigned count) noexcept
                : cursors_{std::move(cursors)}, count_{count}
            {
            }

            Owner       cursors_;
            std::size_t count_ = 0;
        };

        /**
         * @brief 拥有引擎交出的记号数组：析构时交还给引擎。
         *
         * @internal
         * 记号数组是引擎在堆上分配的，交还时要带上取记号时用到的翻译单
         * 元与记号个数，两者都记在删除器里。数组指针由带删除器的拥有型
         * 指针持有，交还调用只出现在删除器的函数体里。数组只在取用它的
         * 那个函数里读一遍，所以不移动也不拷贝。区间里词法不出记号时对
         * 象为空，不发生交还。
         */
        class Tokens
        {
        public:
            Tokens(const Tokens&) = delete;
            auto operator=(const Tokens&) -> Tokens& = delete;
            Tokens(Tokens&&) = delete;
            auto operator=(Tokens&&) -> Tokens& = delete;

            /**
             * @brief 把 range 覆盖的源文本切成记号并持有。
             *
             * @param tu    range 所属的翻译单元。
             * @param range 同一个文件内的一段源文本范围。
             */
            [[nodiscard]]
            static auto tokenize(
                const CXTranslationUnit& tu,
                const CXSourceRange&     range) -> Tokens
            {
                Owner    tokens{TokenDeleter{.tu = tu}};
                unsigned count = 0;
                api().clang_tokenize(
                    tu,
                    range,
                    tokens.release_and_get_address_of(),
                    &count);
                // 记号个数是调用之后才知道的：补进删除器，交还时要带上它。
                tokens.get_deleter().count = count;
                return Tokens{std::move(tokens)};
            }

            /** @brief 数组里的记号个数。 */
            [[nodiscard]]
            auto size() const noexcept -> std::size_t
            {
                return tokens_.get_deleter().count;
            }

            /** @brief 第 index 个记号；index 必须小于 size()。 */
            [[nodiscard]]
            auto operator[](std::size_t index) const noexcept -> CXToken
            {
                return tokens_.get()[index];
            }

        private:
            /** @brief 记号数组的删除器：连同翻译单元与记号个数一起记下。 */
            struct TokenDeleter
            {
                CXTranslationUnit tu = nullptr; ///< 取记号时用到的翻译单元
                unsigned          count = 0;    ///< 数组里的记号个数

                auto operator()(CXToken* tokens) const noexcept -> void
                {
                    api().clang_disposeTokens(tu, tokens, count);
                }
            };

            /** @brief 记号数组的拥有者。 */
            using Owner = cg::util::handle::OwnedPtr<CXToken, TokenDeleter>;

            /** @brief 接管引擎交出的数组。 */
            explicit Tokens(Owner tokens) noexcept : tokens_{std::move(tokens)}
            {
            }

            Owner tokens_;
        };

    } // namespace detail

    /**
     * @brief 此（虚）成员函数游标覆写的方法，直接基优先。
     *
     * 非虚函数或无基声明该签名时为空。
     *
     * @internal libclang 解析整条继承链，含 ~D -> ~B 映射。
     */
    [[nodiscard]]
    auto overridden(const CXCursor& c) -> std::vector<CXCursor>
    {
        // 数组一取到就交给拥有者：下面预留容量抛出时，它也随本函数交还。
        const detail::OverriddenCursors cursors =
            detail::OverriddenCursors::of(c);
        const std::size_t     count = cursors.size();
        std::vector<CXCursor> out;
        if (count > 0)
        {
            out.reserve(count);
        }
        for (std::size_t i = 0; i < count; ++i)
        {
            out.push_back(cursors[i]);
        }
        return out;
    }

    /** @brief 特化化游标的模板实参数（非特化游标为 -1）。 */
    [[nodiscard]]
    auto num_template_arguments(const CXCursor& c) noexcept -> int
    {
        return detail::api().clang_Cursor_getNumTemplateArguments(c);
    }

    /** @brief 特化游标第 i 个模板实参类型的拼写（非类型/值实参与坏下标
     *  为 ""）。 */
    [[nodiscard]]
    auto template_argument_type_spelling(const CXCursor& c, int i)
        -> std::string
    {
        if (i < 0 || i >= detail::api().clang_Cursor_getNumTemplateArguments(c))
        {
            return {};
        }
        return Str{
            detail::api().clang_getTypeSpelling(
                detail::api().clang_Cursor_getTemplateArgumentType(c, i))}
            .std_str();
    }

    /**
     * @brief 二元运算游标的运算符码（非二元运算游标为 CX_BO_Invalid）。
     *
     * @internal opcode 是 Sema 建树时定在 AST 节点上的权威判定，不经
     * 源码词法化，宏展开造成的 extent 错位碰不到它——赋值判定（原
     * "'=' 出现在圆括号深度零"的 token 判据判的就是它）一律走这里。
     * 绑定旧名 clang_Cursor_getBinaryOpcode：新名
     * clang_getCursorBinaryOperatorKind 需 LLVM 21 起，旧名自 LLVM 3.6
     * 起全程在列且引擎实现即新名的转发。
     */
    [[nodiscard]]
    auto binary_opcode(const CXCursor& c) noexcept -> CX_BinaryOperatorKind
    {
        return detail::api().clang_Cursor_getBinaryOpcode(c);
    }

    namespace detail
    {

        /**
         * @brief 单语句级 token 扫描的 spelling 区间上限（字节）。
         *
         * @internal token_spellings 的全部消费点都是单表达式/单语句/单
         * 声明内的首符与形态判定，正常形态几十到几百字节；4KB 比实测
         * 最长的正常语句高一个数量级、比宏错位形态（数万字节，见
         * token_range_sane）低一个数量级，两侧都有安全边距。与
         * writes_through_deref 的 4096 节点上限同数量级（同为"防病态
         * 生成物"的界）。
         */
        constexpr unsigned max_statement_token_span = 4096;

        /** @brief 一处源位置的 spelling 落点（所属文件 + 文件内字节偏移）。 */
        struct SpellingEnd
        {
            CXFile   file = nullptr;
            unsigned off = 0;
        };

        [[nodiscard]]
        auto spelling_end(const CXSourceLocation loc) -> SpellingEnd
        {
            SpellingEnd out;
            api().clang_getSpellingLocation(
                loc,
                &out.file,
                nullptr,
                nullptr,
                &out.off);
            return out;
        }

        /**
         * @brief extent 两端的 spelling 位置是否构成同文件内、跨度受
         *        单语句上限约束的有效正向区间。
         *
         * @internal 跨文件区间（宏边界两端各在一处）clang_tokenize 本就
         *           产不出 token；同文件倒置区间只能词法出一个 token
         *           且必属错位垃圾——两者对任何合法扫描都拿不到可用
         *           token，拒绝是零代价的卫生边界。跨度上限那半边：
         *           clang_tokenize 按 range 两端的 spelling 偏移决定词
         *           法化区间，宏展开生成的表达式（SWIG PYTHON 后端把
         *           桥接 API 生成 #define，调用点全部经宏展开）其
         *           extent 两端各落在相距数万字节的不同宏定义处，被词
         *           法化的是两个定义点之间的无关源码——单次调用产出
         *           数千至上万 token、数十毫秒，且 token 内容与本游标
         *           无关，任何判定消费它都是误报。跨度越界即拒绝
         *           tokenize（调用方拿空 token 序列，与"宁漏勿误"的
         *           判定纪律一致）。
         */
        [[nodiscard]]
        auto token_range_sane(const CXSourceRange& range) -> bool
        {
            const SpellingEnd begin =
                spelling_end(api().clang_getRangeStart(range));
            const SpellingEnd end =
                spelling_end(api().clang_getRangeEnd(range));
            return begin.file != nullptr && end.file == begin.file
                   && begin.off <= end.off
                   && end.off - begin.off <= max_statement_token_span;
        }

    }

    /**
     * @brief 覆盖游标 extent 的原始 token 拼写（语句级卫生闸内）。
     *
     * @internal 用于对预处理指令与单表达式/单语句做 token 扫描——部分
     * libclang 构建上 INCLUSION_DIRECTIVE 元数据不可靠。extent 两端
     * spelling 位置错位（宏展开形态）或跨度超过单语句语义上限时返回
     * 空：错位区间的 token 是别处宏定义的源码，消费它只会误报（闸的
     * 语义论证见 detail::token_range_sane）。
     */
    [[nodiscard]]
    auto token_spellings(const CXCursor& c) -> std::vector<std::string>
    {
        std::vector<std::string> out;
        const CXTranslationUnit  tu =
            detail::api().clang_Cursor_getTranslationUnit(c);
        if (tu == nullptr)
        {
            return out;
        }
        const CXSourceRange range = detail::api().clang_getCursorExtent(c);
        if (!detail::token_range_sane(range))
        {
            return out;
        }
        // 记号数组一取到就交给拥有者：逐个取拼写时抛出，它也随本函数交还。
        const detail::Tokens tokens = detail::Tokens::tokenize(tu, range);
        for (std::size_t i = 0; i < tokens.size(); ++i)
        {
            out.push_back(
                Str{detail::api().clang_getTokenSpelling(tu, tokens[i])}
                    .std_str());
        }
        return out;
    }

    /**
     * @brief 被引用名在源码里是否显式写了嵌套名限定符
     *        （ns:: / Base:: / ::）。
     *
     * 判据是纯 AST 位置信息：带 WantQualifier 标志的引用名范围会把
     * nested-name-specifier 并入首段，与裸名范围不等即限定符在场。
     *
     * @internal 与 token 判据（extent 词法化找 "::"）语义同面且互补：
     * 本判据不经词法化，不受宏展开的 spelling 错位影响（token 侧在错位
     * 形态下被卫生闸拒绝而漏报），实参限定天然排除（只看被引用名自身）。
     * 非引用形态（指针间接调用等）两范围同为兜底值或 null，返回 false
     * 与"未写限定"同面。已知缺口：依赖重载集（UnresolvedLookupExpr）
     * 取不到限定符位置，两范围相同恒返回 false——由调用方在被调子式的
     * 限定符子游标（NamespaceRef）判据互补。
     */
    [[nodiscard]]
    auto reference_name_includes_qualifier(const CXCursor& c) -> bool
    {
        const CXSourceRange bare =
            detail::api().clang_getCursorReferenceNameRange(c, 0, 0);
        const CXSourceRange with_qualifier =
            detail::api().clang_getCursorReferenceNameRange(
                c,
                CXNameRange_WantQualifier | CXNameRange_WantSinglePiece,
                0);
        if (detail::api().clang_Range_isNull(bare)
            || detail::api().clang_Range_isNull(with_qualifier))
        {
            return false;
        }
        return !detail::api().clang_equalRanges(bare, with_qualifier);
    }

    /**
     * @brief 声明游标的 AST 重打印文本（编译器按语义重建，宏已展开）。
     *
     * 非声明形态返回空串。释放义务（CXString）由 Str 封装履行。
     *
     * @internal 与源文本的关键差别：打印走的是语义 AST，说明符以展开后
     * 的形态输出——`#define CXP constexpr` 生成的说明符在打印文本里就是
     * constexpr 本词，而源文件前缀里只有宏别名。函数**定义**的打印含整
     * 个函数体，只应消费声明头的判据必须自行截断（见 extract 侧
     * is_constexpr_decl 的截体与剥字符串两道精化）。打印策略传空指针：
     * 接口文档明确此时用默认策略（与 clang_getCursorPrintingPolicy 同源
     * 构造，均取自 TU 上下文的默认 PrintingPolicy），可免一次策略堆分配
     * 与释放。
     */
    [[nodiscard]]
    auto pretty_printed_decl(const CXCursor& c) -> std::string
    {
        return Str{detail::api().clang_getCursorPrettyPrinted(c, nullptr)}
            .std_str();
    }

    /**
     * @brief 声明前导说明符段的原始源文本（extent 起点 到 游标名字
     * 位置 的文件字节直读）。
     *
     * 范围不能当作同文件纯文本信任时（extent 与名字在不同文件、缓冲
     * 不可用、或名字拼写不在其文件位置——即宏生成的声明）返回
     * nullopt。
     *
     * @internal
     * 消费者是显式 defaulted 成员的说明符检测：打印器对 "= default"
     * 分支结构性丢弃 constexpr 说明符（实测各 PrintingPolicy 开关下
     * 均如此；"= delete" 与常规函数保留），此路只对 defaulted 形态
     * 直读源文本兜底。直读是文件缓冲上的字节扫描，零 tokenize——
     * clang_tokenize 每次调用都从文件头重新词法化，对多定义文件是
     * 平方级（SWIG 生成的翻译单元曾把 68 秒访问时间的 99% 花在
     * 6.6 千次这样的扫描上），绝不做它的回退。名字必须恰好写在
     * 它的文件位置所指处：拼写在别处（#define 内）意味着声明由宏
     * 生成，原始字节范围证明不了任何事。
     */
    [[nodiscard]]
    auto specifier_prefix_text(const CXCursor& c) -> std::optional<std::string>
    {
        const CXTranslationUnit tu =
            detail::api().clang_Cursor_getTranslationUnit(c);
        if (tu == nullptr)
        {
            return std::nullopt;
        }
        const CXSourceRange extent = detail::api().clang_getCursorExtent(c);
        CXFile              begin_file = nullptr, name_file = nullptr;
        unsigned            begin_off = 0, name_off = 0;
        detail::api().clang_getFileLocation(
            detail::api().clang_getRangeStart(extent),
            &begin_file,
            nullptr,
            nullptr,
            &begin_off);
        detail::api().clang_getFileLocation(
            detail::api().clang_getCursorLocation(c),
            &name_file,
            nullptr,
            nullptr,
            &name_off);
        if (begin_file == nullptr || begin_file != name_file
            || name_off < begin_off)
        {
            return std::nullopt;
        }
        CXFile   spell_file = nullptr;
        unsigned spell_off = 0;
        detail::api().clang_getSpellingLocation(
            detail::api().clang_getCursorLocation(c),
            &spell_file,
            nullptr,
            nullptr,
            &spell_off);
        if (spell_file != begin_file || spell_off != name_off)
        {
            return std::nullopt;
        }
        std::size_t size = 0;
        const char* data =
            detail::api().clang_getFileContents(tu, begin_file, &size);
        if (data == nullptr || begin_off >= size)
        {
            return std::nullopt;
        }
        const std::size_t end = std::min<std::size_t>(name_off, size);
        return std::string{data + begin_off, end - begin_off};
    }

    /** @brief 从调用表达式直读出的被调方源文字与宏展开标记。 */
    struct CalleeExprText
    {
        std::string text;
        bool        from_macro = false;
    };

    namespace detail
    {
        inline constexpr unsigned    max_callee_expr_span = 256;
        inline constexpr std::size_t max_callee_text_len = 128;

        struct FileSpan
        {
            CXFile   file = nullptr;
            unsigned begin = 0;
            unsigned end = 0;
            bool     from_macro = false;
        };

        struct FirstChildState
        {
            CXCursor child{};
            bool     found = false;
        };

        auto take_first_child(
            CXCursor cursor,
            CXCursor /*parent*/,
            CXClientData data) -> CXChildVisitResult
        {
            auto* state = static_cast<FirstChildState*>(data);
            state->child = cursor;
            state->found = true;
            return CXChildVisit_Break;
        }

        /** @brief 在宏展开被调表达式的子节点中提取重载/模板/成员引用游标。 */
        auto take_macro_callee_child(
            CXCursor cursor,
            CXCursor /*parent*/,
            CXClientData data) -> CXChildVisitResult
        {
            const CXCursorKind k = api().clang_getCursorKind(cursor);
            if (k == CXCursor_OverloadedDeclRef || k == CXCursor_TemplateRef
                || k == CXCursor_MemberRef)
            {
                auto* state = static_cast<FirstChildState*>(data);
                state->child = cursor;
                state->found = true;
                return CXChildVisit_Break;
            }
            return CXChildVisit_Continue;
        }

        [[nodiscard]]
        auto file_span_of(const CXSourceRange& range) -> FileSpan
        {
            FileSpan               out;
            CXFile                 ef = nullptr;
            CXFile                 sbf = nullptr;
            CXFile                 sef = nullptr;
            CXFile                 xbf = nullptr;
            CXFile                 xef = nullptr;
            unsigned               sb = 0;
            unsigned               se = 0;
            unsigned               xb = 0;
            unsigned               xe = 0;
            const CXSourceLocation start = api().clang_getRangeStart(range);
            const CXSourceLocation finish = api().clang_getRangeEnd(range);
            api().clang_getFileLocation(
                start,
                &out.file,
                nullptr,
                nullptr,
                &out.begin);
            api()
                .clang_getFileLocation(finish, &ef, nullptr, nullptr, &out.end);
            api().clang_getSpellingLocation(start, &sbf, nullptr, nullptr, &sb);
            api()
                .clang_getSpellingLocation(finish, &sef, nullptr, nullptr, &se);
            api()
                .clang_getExpansionLocation(start, &xbf, nullptr, nullptr, &xb);
            api().clang_getExpansionLocation(
                finish,
                &xef,
                nullptr,
                nullptr,
                &xe);
            if (out.file == nullptr || ef != out.file || out.end < out.begin)
            {
                out.from_macro =
                    out.file != nullptr
                    && (ef != out.file || sbf != out.file || xbf != out.file);
                out.file = nullptr;
                return out;
            }
            out.from_macro = sbf != out.file || sef != out.file
                             || sb != out.begin || se != out.end
                             || xbf != out.file || xef != out.file
                             || xb != out.begin || xe != out.end;
            return out;
        }

        [[nodiscard]]
        constexpr auto callee_ident_char(char ch) noexcept -> bool
        {
            return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
                   || (ch >= '0' && ch <= '9') || ch == '_';
        }

        [[nodiscard]]
        constexpr auto callee_ws_char(char ch) noexcept -> bool
        {
            return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
        }

        /** @brief 跳过缓冲中 pos 起的空白与注释，返回首个代码字节下标。 */
        [[nodiscard]]
        auto skip_ws_and_comments(
            std::string_view buf,
            std::size_t      pos,
            std::size_t      limit) -> std::size_t
        {
            while (pos < limit)
            {
                if (callee_ws_char(buf[pos]))
                {
                    ++pos;
                    continue;
                }
                if (pos + 1 < limit && buf[pos] == '/' && buf[pos + 1] == '/')
                {
                    pos += 2;
                    while (pos < limit && buf[pos] != '\n')
                    {
                        ++pos;
                    }
                    continue;
                }
                if (pos + 1 < limit && buf[pos] == '/' && buf[pos + 1] == '*')
                {
                    pos += 2;
                    while (pos + 1 < limit
                           && !(buf[pos] == '*' && buf[pos + 1] == '/'))
                    {
                        ++pos;
                    }
                    pos = pos + 1 < limit ? pos + 2 : limit;
                    continue;
                }
                break;
            }
            return pos;
        }

        /** @brief 在给定区间内找第一个尖括号深度为零的 '(' 或 '{'。 */
        [[nodiscard]]
        auto find_call_opener(
            std::string_view buf,
            std::size_t      begin,
            std::size_t      limit) -> std::optional<std::size_t>
        {
            int         angle = 0;
            std::size_t i = begin;
            while (i < limit)
            {
                const std::size_t next = skip_ws_and_comments(buf, i, limit);
                if (next != i)
                {
                    i = next;
                    continue;
                }
                const char ch = buf[i];
                if (ch == '"' || ch == '\'')
                {
                    const char q = ch;
                    ++i;
                    while (i < limit && buf[i] != q)
                    {
                        i += buf[i] == '\\' ? 2 : 1;
                    }
                    if (i < limit)
                    {
                        ++i;
                    }
                    continue;
                }
                if (ch == '<')
                {
                    ++angle;
                }
                else if (ch == '>' && angle > 0)
                {
                    --angle;
                }
                else if (angle == 0 && (ch == '(' || ch == '{'))
                {
                    return i;
                }
                ++i;
            }
            return std::nullopt;
        }

        /** @brief 折叠换行与连续空白为单空格并限长。 */
        [[nodiscard]]
        auto collapse_callee_text(std::string_view raw) -> std::string
        {
            std::string out;
            out.reserve(std::min(raw.size(), max_callee_text_len));
            bool pending_space = false;
            for (const char ch : raw)
            {
                if (callee_ws_char(ch))
                {
                    if (!out.empty())
                    {
                        pending_space = true;
                    }
                    continue;
                }
                if (pending_space)
                {
                    if (out.size() >= max_callee_text_len)
                    {
                        break;
                    }
                    out.push_back(' ');
                    pending_space = false;
                }
                if (out.size() >= max_callee_text_len)
                {
                    break;
                }
                out.push_back(ch);
            }
            while (!out.empty() && out.back() == ' ')
            {
                out.pop_back();
            }
            return out;
        }

        /** @brief 被调方文字是否指向运算符调用或显式转型、内建基础类型转型。
         */
        [[nodiscard]]
        auto is_non_call_callee_text(std::string_view text) -> bool
        {
            if (text.empty())
            {
                return true;
            }
            constexpr std::string_view casts[] = {
                "static_cast",
                "dynamic_cast",
                "const_cast",
                "reinterpret_cast"};
            for (const std::string_view kw : casts)
            {
                if (text.starts_with(kw)
                    && (text.size() == kw.size()
                        || !callee_ident_char(text[kw.size()])))
                {
                    return true;
                }
            }
            for (std::size_t pos = text.find("operator");
                 pos != std::string_view::npos;
                 pos = text.find("operator", pos + 8))
            {
                const bool left_ok =
                    pos == 0 || !callee_ident_char(text[pos - 1]);
                const bool right_ok =
                    pos + 8 == text.size() || !callee_ident_char(text[pos + 8]);
                if (left_ok && right_ok)
                {
                    return true;
                }
            }
            constexpr std::string_view builtins[] = {
                "void",
                "bool",
                "char",
                "wchar_t",
                "char8_t",
                "char16_t",
                "char32_t",
                "short",
                "int",
                "long",
                "float",
                "double",
                "signed",
                "unsigned"};
            bool        any_word = false;
            bool        all_builtin = true;
            std::size_t pos = 0;
            while (pos < text.size())
            {
                while (pos < text.size() && text[pos] == ' ')
                {
                    ++pos;
                }
                if (pos >= text.size())
                {
                    break;
                }
                const std::size_t start = pos;
                while (pos < text.size() && text[pos] != ' ')
                {
                    ++pos;
                }
                any_word = true;
                const std::string_view word = text.substr(start, pos - start);
                bool                   hit = false;
                for (const std::string_view b : builtins)
                {
                    if (word == b)
                    {
                        hit = true;
                        break;
                    }
                }
                if (!hit)
                {
                    all_builtin = false;
                    break;
                }
            }
            return any_word && all_builtin;
        }
    } // namespace detail

    /**
     * @brief 游标拼写是否为运算符名（以 "operator" 开头且后接串尾或非标识符
     *        字符，避免误把 operator_run、operators 等普通函数名当成运算符）。
     */
    [[nodiscard]]
    auto is_operator_spelling(std::string_view name) noexcept -> bool
    {
        return name.starts_with("operator")
               && (name.size() == 8 || !detail::callee_ident_char(name[8]));
    }

    /**
     * @brief 被调名字是否属于不建调用边的名字：运算符与实现内部前缀。
     *
     * @internal 抽取层与分析层发现模板实例时共用，两层才会跳过同一批调用。
     */
    [[nodiscard]]
    auto is_ignored_callee_name(std::string_view name) noexcept -> bool
    {
        return is_operator_spelling(name) || name.starts_with("_M_")
               || name.starts_with("__") || name.starts_with("_X");
    }

    /** @brief 取游标的第一个直接子游标；无子游标时返回空游标。 */
    [[nodiscard]]
    auto first_direct_child(const CXCursor& cur) -> CXCursor
    {
        detail::FirstChildState state;
        detail::api().clang_visitChildren(
            cur,
            detail::take_first_child,
            &state);
        return state.found ? state.child : CXCursor{};
    }

    /**
     * @brief 从文件内存缓冲直读调用表达式的被调方源文字（零分词）。
     *
     * @param call_expr 调用表达式游标（非 CallExpr、运算符调用或非调用语法
     *                  表达式返回空）。
     * @return 被调方源文字与是否经宏展开；跨度超上限或非调用形态返回空。
     *
     * @internal 与 specifier_prefix_text 复用同一文件缓冲直读纪律，绝不调用
     *           clang_tokenize（同文件多次分词为平方级开销）。优先取首个非类
     *           型前缀子游标的源范围，并校验紧随其后是 '(' 或 '{' 以排除依赖
     *           运算符表达式；函数式构造形态（如 std::string(k)）首个子游标是
     *           命名空间或类型引用，改为在调用起点到首个深度零 '(' 或 '{' 间
     *           直切。宏展开无法直切时退回游标拼写。
     */
    [[nodiscard]]
    auto callee_expr_text(const CXCursor& call_expr)
        -> std::optional<CalleeExprText>
    {
        if (kind(call_expr) != CXCursor_CallExpr)
        {
            return std::nullopt;
        }
        const std::string call_sp = spelling(call_expr);
        if (is_operator_spelling(call_sp))
        {
            return std::nullopt;
        }
        const CXTranslationUnit tu =
            detail::api().clang_Cursor_getTranslationUnit(call_expr);
        if (tu == nullptr)
        {
            return std::nullopt;
        }

        const CXCursor first_child = first_direct_child(call_expr);

        const detail::FileSpan call_span = detail::file_span_of(
            detail::api().clang_getCursorExtent(call_expr));
        bool        from_macro = call_span.from_macro;
        std::string raw_text;

        if (call_span.file != nullptr && !call_span.from_macro)
        {
            std::size_t buf_size = 0;
            const char* data = detail::api().clang_getFileContents(
                tu,
                call_span.file,
                &buf_size);
            if (data != nullptr && call_span.begin < buf_size
                && call_span.end <= buf_size)
            {
                const std::string_view buf{data, buf_size};
                bool                   matched_child = false;
                if (!is_null(first_child))
                {
                    const CXCursorKind ck = kind(first_child);
                    const bool type_prefix = ck == CXCursor_NamespaceRef
                                             || ck == CXCursor_TypeRef
                                             || ck == CXCursor_TemplateRef;
                    const detail::FileSpan child_span = detail::file_span_of(
                        detail::api().clang_getCursorExtent(first_child));
                    if (child_span.from_macro)
                    {
                        from_macro = true;
                    }
                    else if (
                        !type_prefix && child_span.file == call_span.file
                        && child_span.begin == call_span.begin
                        && child_span.end > child_span.begin
                        && child_span.end <= call_span.end)
                    {
                        if (child_span.end - child_span.begin
                            <= detail::max_callee_expr_span)
                        {
                            const std::size_t after =
                                detail::skip_ws_and_comments(
                                    buf,
                                    child_span.end,
                                    call_span.end);
                            if (after < call_span.end
                                && (buf[after] == '(' || buf[after] == '{'))
                            {
                                raw_text.assign(buf.substr(
                                    child_span.begin,
                                    child_span.end - child_span.begin));
                                matched_child = true;
                            }
                            else
                            {
                                return std::nullopt;
                            }
                        }
                        else
                        {
                            return std::nullopt;
                        }
                    }
                }
                if (!matched_child && !from_macro)
                {
                    const std::size_t scan_limit = std::min<std::size_t>(
                        call_span.end,
                        static_cast<std::size_t>(call_span.begin)
                            + detail::max_callee_expr_span);
                    if (const auto opener = detail::find_call_opener(
                            buf,
                            call_span.begin,
                            scan_limit);
                        opener.has_value() && *opener > call_span.begin)
                    {
                        raw_text.assign(buf.substr(
                            call_span.begin,
                            *opener - call_span.begin));
                    }
                    else
                    {
                        return std::nullopt;
                    }
                }
            }
        }

        if (raw_text.empty() && from_macro)
        {
            raw_text = call_sp;
            if (raw_text.empty() && !is_null(first_child))
            {
                raw_text = spelling(first_child);
                if (raw_text.empty())
                {
                    detail::FirstChildState ref_child;
                    detail::api().clang_visitChildren(
                        first_child,
                        detail::take_macro_callee_child,
                        &ref_child);
                    if (ref_child.found)
                    {
                        raw_text = spelling(ref_child.child);
                    }
                }
            }
        }
        std::string collapsed = detail::collapse_callee_text(raw_text);
        if (detail::is_non_call_callee_text(collapsed))
        {
            return std::nullopt;
        }
        return CalleeExprText{
            .text = std::move(collapsed),
            .from_macro = from_macro};
    }

    [[nodiscard]]
    auto semantic_parent(const CXCursor& c) noexcept -> CXCursor
    {
        return detail::api().clang_getCursorSemanticParent(c);
    }

    [[nodiscard]]
    auto lexical_parent(const CXCursor& c) noexcept -> CXCursor
    {
        return detail::api().clang_getCursorLexicalParent(c);
    }

    [[nodiscard]]
    auto referenced(const CXCursor& c) noexcept -> CXCursor
    {
        return detail::api().clang_getCursorReferenced(c);
    }

    /**
     * @brief 此游标特化自的主模板（若有）；否则空游标（见 is_null）。
     *
     * @internal c 是模板实例化（非模板本尊）时返回来源模板声明——隐式/
     * 显式实例化的函数与记录体随使用方 TU 展开在 AST 上，referenced 游标
     * 即实例 decl；本尊（模板定义处）返回空。是"界外但可见"与"界外且
     * 不可见"的分野点。
     */
    [[nodiscard]]
    auto specialized_template(const CXCursor& c) noexcept -> CXCursor
    {
        return detail::api().clang_getSpecializedCursorTemplate(c);
    }

    /**
     * @brief 游标的 USR（统一符号解析名）；无 USR 或垃圾游标为空串。
     *
     * @internal 同一声明的 USR 在同一 TU 内稳定，是跨访问形态（表达式引用
     * 与声明游标）比对字段/变量身份的依据。
     */
    [[nodiscard]]
    auto usr(const CXCursor& c) -> std::string
    {
        return Str{detail::api().clang_getCursorUSR(c)}.std_str();
    }

    /**
     * @brief 解析游标对应的定义游标；若自身已是定义则原样返回，否则查找
     *        definition_of；若仍为空或非定义则返回空游标。
     *
     * @param c 待解析的声明或引用游标。
     * @return 有效的定义游标；找不到定义时返回值初始化的空游标。
     */
    [[nodiscard]]
    inline auto resolve_definition(const CXCursor& c) noexcept -> CXCursor
    {
        if (is_null(c))
        {
            return {};
        }
        const CXCursor def = is_definition(c) ? c : definition_of(c);
        if (is_null(def) || !is_definition(def))
        {
            return {};
        }
        return def;
    }

    /**
     * @brief 沿特化链循环折回主模板声明；若游标本身不是模板实例则返回原游标。
     *
     * @param c 待归约的游标（函数、成员函数或记录实例）。
     * @return 最外层主模板声明游标；非特化游标原样返回 c。
     *
     * @internal 类模板的成员函数模板调用一次 specialized_template 只剥到
     *           类实例下的成员函数模板（语义父节点仍是类实例），继续剥才能
     *           到达主类模板里的成员函数模板本尊；循环上界 8 层防止异常环，
     *           遇到空游标、无效区间游标或自身相等即止步。
     */
    [[nodiscard]]
    auto primary_template_of(const CXCursor& c) noexcept -> CXCursor
    {
        CXCursor cur = c;
        for (int depth = 0; depth < 8; ++depth)
        {
            const CXCursor next = specialized_template(cur);
            if (is_null(next) || equal_cursors(next, cur))
            {
                break;
            }
            const CXCursorKind k = kind(next);
            if (k >= CXCursor_FirstInvalid && k <= CXCursor_LastInvalid)
            {
                break;
            }
            cur = next;
        }
        return cur;
    }

    [[nodiscard]]
    auto location(const CXCursor& c) -> SourceLocation
    {
        return detail::file_location(detail::api().clang_getCursorLocation(c));
    }

    [[nodiscard]]
    auto extent(const CXCursor& c) -> SourceExtent
    {
        const CXSourceRange range = detail::api().clang_getCursorExtent(c);
        return SourceExtent{
            .begin =
                detail::file_location(detail::api().clang_getRangeStart(range)),
            .end =
                detail::file_location(detail::api().clang_getRangeEnd(range))};
    }

    /**
     * @brief 游标类型的拼写（函数游标得到的是完整函数类型，如
     * "int (ns::Widget &)"）。
     */
    [[nodiscard]]
    auto type_spelling(const CXCursor& c) -> std::string
    {
        return Str{detail::api().clang_getTypeSpelling(
                       detail::api().clang_getCursorType(c))}
            .std_str();
    }

    /** @brief 函数型游标的返回类型拼写。 */
    [[nodiscard]]
    auto result_type_spelling(const CXCursor& c) -> std::string
    {
        return Str{detail::api().clang_getTypeSpelling(
                       detail::api().clang_getCursorResultType(c))}
            .std_str();
    }
    /** @} */

} // namespace cg::clang
