module;
#include <clang-c/Index.h> // 第三方头文件，仅限全局模块片段

/**
 * @module cg.clang.capi.type
 *
 * @brief 类型判定域：声明类型记录走查、TypeClass 分类与逐层剥型、canonical
 *        拼写与指针/引用判定、类型别名所指声明的取法、children 收集，以及
 *        模板特化的打印实参与可读写法。
 */
export module cg.clang.capi.type;

import std;
import cg.clang.loader;
import cg.util; // 伞形模块；此处用的是 cg.util.guard（崩溃防护）
import cg.util.cpplex;
import cg.util.xxhash;
import cg.clang.capi.api;
import cg.clang.capi.model;
import cg.clang.capi.cursor;

export {
    using ::CX_BinaryOperatorKind;
    using ::CXCursor;
    using ::CXCursorKind;
}

export namespace cg::clang
{

    namespace detail
    {

        /**
         * @brief 声明类型记录走查的一个递归步。
         *
         * 下穿 cv/引用/指针/数组/typedef 糖，收集记录声明游标，并跟随模板
         * 实参类型，使模板特化内嵌套的项目类型（std::vector`<Widget>` ->
         * Widget）也浮现。依赖类型（模板参数）与非记录类型终止该分支。
         *
         * @internal
         * 有界：深度上限防病态糖链，记录上限防深嵌套实参表。模板特化类型
         * 在此 libclang 构建上以 Unexposed"按书写"形态浮现
         * （std::vector`<Widget>`、Box`<int>`）：书写的模板实参保持可查、规范
         * 类型是 Record 节点（声明 + 完整实参表、含默认实参）——两者都走，
         * USR 去重吸收重叠；但绝不递归进另一个 Unexposed 的规范类型（依赖
         * 名规范化为自身，那不会终止）。'int Widget::*' /
         * 'void (Widget::*)(Widget&)'：类类型命名拥有式记录；指针所指（数据
         * 或函数类型）携带自身引用、按任何声明类型一样走查。
         * clang_Type_getClassType 是抵达该类类型的唯一 C API 通路，但
         * libclang（23.x 上观察到）在成员指针为依赖时于其内部解引用
         * NULL——即未实例化模板模式中的 'void (U::*)(void)' 参数形状，其
         * 类半边是模板参数上的嵌名说明符。C API 无法在调用前检测该依赖性
         * （彼处指针所指是普通非依赖类型，也没有类型级查询暴露类半边的
         * 形状），故该调用在硬件错误防护下运行而非被丢弃：一个依赖模式
         * 损失的恰是这一条拥有式记录边（记录在那里反正未解析），而每个
         * 非依赖成员指针保住它的 USES 边——此走查为之存在的铸边。引擎在
         * 被防护的错误后继续服务（探针验证：同一 TU 上稍后的非依赖类
         * 类型查询正常回答），走查与访问的其余部分不受扰。回调形状：
         * std::function<Gadget()> 与 std::function<void(Widget&)> 把函数类型
         * 暴露为模板实参，函数指针/typedef 类型直接内嵌它；记录在结果类型
         * 与每个参数类型中浮现。
         */
        void record_decls_of_type(
            const CXType&          t,
            int                    depth,
            std::vector<CXCursor>& out,
            cg::util::StringSet&   seen)
        {
            constexpr int         MAX_DEPTH = 8;
            constexpr std::size_t MAX_RECORDS = 32;
            if (depth > MAX_DEPTH || out.size() >= MAX_RECORDS)
            {
                return;
            }
            switch (t.kind)
            {
            case CXType_Pointer:
            case CXType_LValueReference:
            case CXType_RValueReference:
                record_decls_of_type(
                    api().clang_getPointeeType(t),
                    depth + 1,
                    out,
                    seen);
                return;
            case CXType_ConstantArray:
            case CXType_IncompleteArray:
            case CXType_VariableArray:
            case CXType_DependentSizedArray:
                record_decls_of_type(
                    api().clang_getElementType(t),
                    depth + 1,
                    out,
                    seen);
                return;
            case CXType_Elaborated:
                record_decls_of_type(
                    api().clang_Type_getNamedType(t),
                    depth + 1,
                    out,
                    seen);
                return;
            case CXType_Typedef:
            case CXType_Auto:
            {
                const CXType canon = api().clang_getCanonicalType(t);
                if (canon.kind != t.kind)
                { // 未推导的 auto 规范化为自身
                    record_decls_of_type(canon, depth + 1, out, seen);
                }
                return;
            }
            case CXType_Attributed:
                record_decls_of_type(
                    api().clang_Type_getModifiedType(t),
                    depth + 1,
                    out,
                    seen);
                return;
            case CXType_Record:
            {
                const CXCursor decl = api().clang_getTypeDeclaration(t);
                if (!api().clang_Cursor_isNull(decl))
                {
                    const std::string usr =
                        Str{api().clang_getCursorUSR(decl)}.std_str();
                    if (!usr.empty() && seen.insert(usr).second)
                    {
                        out.push_back(decl);
                    }
                }
                const int argc = api().clang_Type_getNumTemplateArguments(t);
                for (int i = 0; i < argc && out.size() < MAX_RECORDS; ++i)
                {
                    record_decls_of_type(
                        api().clang_Type_getTemplateArgumentAsType(t, i),
                        depth + 1,
                        out,
                        seen);
                }
                return;
            }
            case CXType_Unexposed:
            {
                const int argc = api().clang_Type_getNumTemplateArguments(t);
                for (int i = 0; i < argc && out.size() < MAX_RECORDS; ++i)
                {
                    record_decls_of_type(
                        api().clang_Type_getTemplateArgumentAsType(t, i),
                        depth + 1,
                        out,
                        seen);
                }
                const CXType canon = api().clang_getCanonicalType(t);
                if (canon.kind == CXType_Record)
                {
                    record_decls_of_type(canon, depth + 1, out, seen);
                }
                return;
            }
            case CXType_MemberPointer:
            {
                CXType cls{};
                if (cg::util::guard::run_guarded(
                        [&] { cls = api().clang_Type_getClassType(t); }))
                {
                    record_decls_of_type(cls, depth + 1, out, seen);
                }
                record_decls_of_type(
                    api().clang_getPointeeType(t),
                    depth + 1,
                    out,
                    seen);
                return;
            }
            case CXType_FunctionProto:
            case CXType_FunctionNoProto:
            {
                record_decls_of_type(
                    api().clang_getResultType(t),
                    depth + 1,
                    out,
                    seen);
                const int argc = api().clang_getNumArgTypes(t);
                for (int i = 0; i < argc && out.size() < MAX_RECORDS; ++i)
                {
                    record_decls_of_type(
                        api().clang_getArgType(t, static_cast<unsigned>(i)),
                        depth + 1,
                        out,
                        seen);
                }
                return;
            }
            default:
                return; // 内建、枚举、依赖名等
            }
        }

    } // namespace detail

    /**
     * @brief c 的声明类型引用的每个记录的声明游标（USES 边目标）。
     *
     * 函数型游标取结果类型，字段/变量/参数取声明类型。下穿途中剥掉
     * cv/引用/指针/数组包装（Widget*、const Widget& 与 Widget[4] 都引用
     * Widget），typedef 经规范类型解析，模板实参类型递归走查（Box<
     * Widget> 字段同时引用 Box 与 Widget），成员指针引用其类类型
     * （int Widget::* 引用 Widget），函数类型经结果 + 参数走查
     * （std::function<Gadget()> 与接受 Widget& 的回调引用 Gadget/Widget）。
     * 特化游标原样返回；把它们折叠到主模板是调用方的策略（它持有项目
     * 允许清单）。顺序为类型走查序、按 USR 去重。
     *
     * @internal 函数型游标取结果类型（构造/析构与非函数上为 Invalid，
     * 它们改取自身声明类型——构造函数的游标类型是其函数类型，走查无
     * 所获）。
     */
    [[nodiscard]]
    auto declared_type_record_decls(const CXCursor& c) -> std::vector<CXCursor>
    {
        std::vector<CXCursor> out;
        CXType                t = detail::api().clang_getCursorResultType(c);
        if (t.kind == CXType_Invalid)
        {
            t = detail::api().clang_getCursorType(c);
        }
        cg::util::StringSet seen;
        detail::record_decls_of_type(t, 0, out, seen);
        return out;
    }

    /**
     * @brief 类型形状的粗分类（cg.analysis 的类型线索门面）。
     *
     * @internal 不导出裸 CXType：调用方只需要形状判别，具体类型查询走下方
     * 返回游标的包装。值刻意按 clang-c 的常用族分组，非逐 kind 镜像。
     */
    enum class TypeClass : std::uint8_t
    {
        Invalid = 0,
        Pointer,
        LValueReference,
        RValueReference,
        Record,
        Enumeration,
        Typedef,
        Auto,
        Elaborated,
        Unexposed,
        Dependent,
        MemberPointer,
        Array,
        Function,
        Builtin,
        Other,
    };

    namespace detail
    {

        auto classify_type(CXType t) -> TypeClass
        {
            switch (t.kind)
            {
            case CXType_Invalid:
                return TypeClass::Invalid;
            case CXType_Pointer:
                return TypeClass::Pointer;
            case CXType_LValueReference:
                return TypeClass::LValueReference;
            case CXType_RValueReference:
                return TypeClass::RValueReference;
            case CXType_Record:
                return TypeClass::Record;
            case CXType_Enum:
                return TypeClass::Enumeration;
            case CXType_Typedef:
                return TypeClass::Typedef;
            case CXType_Auto:
                return TypeClass::Auto;
            case CXType_Elaborated:
                return TypeClass::Elaborated;
            case CXType_Unexposed:
                return TypeClass::Unexposed;
            case CXType_Dependent:
                return TypeClass::Dependent;
            case CXType_MemberPointer:
                return TypeClass::MemberPointer;
            case CXType_ConstantArray:
            case CXType_IncompleteArray:
            case CXType_VariableArray:
            case CXType_DependentSizedArray:
                return TypeClass::Array;
            case CXType_FunctionProto:
            case CXType_FunctionNoProto:
                return TypeClass::Function;
            default:
                return CXType_FirstBuiltin <= t.kind
                               && t.kind <= CXType_LastBuiltin
                           ? TypeClass::Builtin
                           : TypeClass::Other;
            }
        }

        /**
         * @brief 剥掉指针/引用/elaborated/typedef/attributed 糖，停在记录/枚举
         *        或第一个不可解的 kind 上。
         *
         * @internal 绝不调用 clang_Type_getClassType（依赖成员指针上的已知崩溃
         * 面）；这里只需要记录声明。
         */
        auto peel_type(CXType t) -> CXType
        {
            for (int depth = 0; depth < 8; ++depth)
            {
                switch (t.kind)
                {
                case CXType_Pointer:
                case CXType_LValueReference:
                case CXType_RValueReference:
                    t = api().clang_getPointeeType(t);
                    break;
                case CXType_Elaborated:
                    t = api().clang_Type_getNamedType(t);
                    break;
                case CXType_Attributed:
                    t = api().clang_Type_getModifiedType(t);
                    break;
                case CXType_Typedef:
                case CXType_Auto:
                {
                    const CXType canon = api().clang_getCanonicalType(t);
                    if (canon.kind == t.kind || canon.kind == CXType_Invalid)
                    {
                        return t;
                    }
                    t = canon;
                    break;
                }
                case CXType_Unexposed:
                {
                    const CXType canon = api().clang_getCanonicalType(t);
                    if (canon.kind == CXType_Unexposed
                        || canon.kind == CXType_Invalid)
                    {
                        return t;
                    }
                    t = canon;
                    break;
                }
                default:
                    return t;
                }
            }
            return t;
        }

        auto declaration_of_type(CXType t) -> CXCursor
        {
            t = peel_type(t);
            if (t.kind != CXType_Record && t.kind != CXType_Enum)
            {
                return CXCursor{};
            }
            return api().clang_getTypeDeclaration(t);
        }

        /**
         * @brief 剥掉指针、引用、数组与 elaborated 关键字这类包装，停在写了
         *        名字的那一层（记录、枚举或别名）。
         *
         * @internal 与 peel_type 的分别：不把别名规范到背后的记录——别名边
         *           的目标就是被书写的那个别名，它背后的记录由那个别名自己
         *           的声明发边。没有暴露的类型（类模板特化、依赖类型）取规范
         *           类型，规范后是记录或枚举才继续，否则停在原处，由调用方按
         *           取不到论。
         */
        auto peel_to_named_type(CXType t) -> CXType
        {
            for (int depth = 0; depth < 8; ++depth)
            {
                switch (t.kind)
                {
                case CXType_Pointer:
                case CXType_LValueReference:
                case CXType_RValueReference:
                    t = api().clang_getPointeeType(t);
                    break;
                case CXType_ConstantArray:
                case CXType_IncompleteArray:
                case CXType_VariableArray:
                case CXType_DependentSizedArray:
                    t = api().clang_getElementType(t);
                    break;
                case CXType_Elaborated:
                    t = api().clang_Type_getNamedType(t);
                    break;
                case CXType_Unexposed:
                {
                    const CXType canon = api().clang_getCanonicalType(t);
                    if (canon.kind != CXType_Record
                        && canon.kind != CXType_Enum)
                    {
                        return t;
                    }
                    t = canon;
                    break;
                }
                default:
                    return t;
                }
            }
            return t;
        }

        /**
         * @brief 类型先规范再剥 layers 层指针后的拼写。
         *
         * @internal 只经 CXType_Pointer 下探（引用/数组/Invalid 中途终止）；
         * pointee 的 canonical 仍是 canonical，故无需逐层再规范化。模板模式体
         * 内的模板形参在此打印为
         * "type-parameter-`<depth>`-`<index>`"（canonical 无 identifier
         * 的结构性输出，C++ 标识符不含 '-' 不可伪造），调用方以此做
         * 零名字参与的形状判别。
         */
        auto canonical_peeled_spelling(CXType t, int layers)
            -> std::optional<std::string>
        {
            if (layers < 0 || t.kind == CXType_Invalid)
            {
                return std::nullopt;
            }
            CXType cur = api().clang_getCanonicalType(t);
            if (cur.kind == CXType_Invalid)
            {
                return std::nullopt;
            }
            for (int i = 0; i < layers; ++i)
            {
                if (cur.kind != CXType_Pointer)
                {
                    return std::nullopt;
                }
                cur = api().clang_getPointeeType(cur);
                if (cur.kind == CXType_Invalid)
                {
                    return std::nullopt;
                }
            }
            return Str{api().clang_getTypeSpelling(cur)}.std_str();
        }

        /**
         * @brief 类型骨架编码器：按规范类型种类递归产出与语言拼写无关的
         *        签名身份串。
         *
         * @internal
         * 成员持有输出缓冲以消除递归出参。先经 clang_getCanonicalType 剥掉
         * typedef 与 elaborated 糖，再按种类编码结构：指针/引用/数组/函数
         * 递归下钻，记录与枚举取声明的统一符号编号，内建类型取种类整数编号
         * （C 的 _Bool 与 C++ 的 bool 同为一种编号）。函数形参最外层的 const
         * 与 volatile 经 strip_top_cv 剥除，指针与引用指向的内层限定词照常
         * 保留。依赖成员指针的类半边经硬件故障防护调用
         * clang_Type_getClassType，
         * 失败时安全回落规范拼写的词法规范化串。依赖长度数组按结构编码成
         * DA(<元素骨架>)，元素经非剥离顶层限定词的递归编码保留其限定词；
         * 依赖类型等无法展开结构的种类统一走词法记号规范化回退，使仅差空白的
         * 依赖类型写法落到同一串，同时保留字符串/字符字面量、预处理数字、
         * 标识符与运算符边界。
         */
        class SkeletonEncoder
        {
        public:
            /** @brief 递归编码一个类型节点。 */
            void encode(CXType t, int depth, bool strip_top_cv)
            {
                constexpr int max_depth = 16;
                const CXType  can = api().clang_getCanonicalType(t);
                if (can.kind == CXType_Invalid)
                {
                    return;
                }
                if (depth >= max_depth)
                {
                    append_unexposed(can, strip_top_cv);
                    return;
                }
                if (can.kind != CXType_FunctionProto
                    && can.kind != CXType_FunctionNoProto)
                {
                    if (!strip_top_cv)
                    {
                        if (api().clang_isConstQualifiedType(can) != 0)
                        {
                            out_.push_back('C');
                        }
                        if (api().clang_isVolatileQualifiedType(can) != 0)
                        {
                            out_.push_back('V');
                        }
                    }
                    if (api().clang_isRestrictQualifiedType(can) != 0)
                    {
                        out_.push_back('R');
                    }
                }
                switch (can.kind)
                {
                case CXType_Pointer:
                    encode_wrapped(
                        "P(",
                        api().clang_getPointeeType(can),
                        depth);
                    return;
                case CXType_LValueReference:
                    encode_wrapped(
                        "L(",
                        api().clang_getPointeeType(can),
                        depth);
                    return;
                case CXType_RValueReference:
                    encode_wrapped(
                        "R(",
                        api().clang_getPointeeType(can),
                        depth);
                    return;
                case CXType_ConstantArray:
                    out_.append("CA");
                    append_int(api().clang_getArraySize(can));
                    encode_wrapped("(", api().clang_getElementType(can), depth);
                    return;
                case CXType_IncompleteArray:
                    encode_wrapped(
                        "IA(",
                        api().clang_getElementType(can),
                        depth);
                    return;
                case CXType_VariableArray:
                    encode_wrapped(
                        "VA(",
                        api().clang_getElementType(can),
                        depth);
                    return;
                case CXType_DependentSizedArray:
                    encode_wrapped(
                        "DA(",
                        api().clang_getElementType(can),
                        depth);
                    return;
                case CXType_Record:
                case CXType_Enum:
                {
                    const CXCursor decl = api().clang_getTypeDeclaration(can);
                    if (!cg::clang::is_null(decl))
                    {
                        const Str usr{api().clang_getCursorUSR(decl)};
                        if (const std::string_view usr_view = usr.view();
                            !usr_view.empty())
                        {
                            out_.push_back('T');
                            append_int(static_cast<int>(can.kind));
                            out_.push_back(':');
                            out_.append(usr_view);
                            return;
                        }
                    }
                    append_unexposed(can, strip_top_cv);
                    return;
                }
                case CXType_FunctionProto:
                {
                    out_.append("F(");
                    encode(api().clang_getResultType(can), depth + 1, false);
                    const int argc = api().clang_getNumArgTypes(can);
                    for (int i = 0; i < argc; ++i)
                    {
                        out_.push_back(';');
                        encode(
                            api().clang_getArgType(
                                can,
                                static_cast<unsigned>(i)),
                            depth + 1,
                            true);
                    }
                    if (api().clang_isFunctionTypeVariadic(can) != 0)
                    {
                        out_.append(";...");
                    }
                    const CXRefQualifierKind refq =
                        api().clang_Type_getCXXRefQualifier(can);
                    if (refq == CXRefQualifier_LValue)
                    {
                        out_.append(";&");
                    }
                    else if (refq == CXRefQualifier_RValue)
                    {
                        out_.append(";&&");
                    }
                    // 函数类型的 const 与 volatile 限定不经
                    // clang_isConstQualifiedType 暴露，须从规范拼写末尾提取。
                    append_fn_trailing_cv(
                        Str{api().clang_getTypeSpelling(can)}.view());
                    out_.push_back(')');
                    return;
                }
                case CXType_FunctionNoProto:
                    encode_wrapped(
                        "FN(",
                        api().clang_getResultType(can),
                        depth);
                    return;
                case CXType_MemberPointer:
                {
                    out_.append("M(");
                    CXType cls{};
                    if (cg::util::guard::run_guarded(
                            [&] { cls = api().clang_Type_getClassType(can); })
                        && cls.kind != CXType_Invalid)
                    {
                        encode(cls, depth + 1, false);
                    }
                    else
                    {
                        append_unexposed(can, false);
                    }
                    out_.push_back(';');
                    encode(api().clang_getPointeeType(can), depth + 1, false);
                    out_.push_back(')');
                    return;
                }
                case CXType_Unexposed:
                case CXType_Dependent:
                    append_unexposed(can, strip_top_cv);
                    return;
                default:
                    out_.push_back('K');
                    append_int(static_cast<int>(can.kind));
                    return;
                }
            }

            /** @brief 取出已编码的骨架串。 */
            [[nodiscard]]
            auto take() && -> std::string
            {
                return std::move(out_);
            }

        private:
            /** @brief 以固定前缀与右括号包裹单个下层类型节点。 */
            void encode_wrapped(
                std::string_view prefix,
                CXType           inner,
                int              depth)
            {
                out_.append(prefix);
                encode(inner, depth + 1, false);
                out_.push_back(')');
            }

            /** @brief 把整数直接十进制追加到输出缓冲，避免临时串分配。 */
            template <std::integral Int>
            void append_int(Int value)
            {
                char buf[32];
                const auto [ptr, ec] =
                    std::to_chars(buf, buf + sizeof(buf), value);
                if (ec == std::errc{})
                {
                    out_.append(buf, static_cast<std::size_t>(ptr - buf));
                }
            }
            /**
             * @brief 依赖或不可展开类型的回退编码：词法切分后以单空格拼接。
             *
             * @internal 顶层形参要求剥除最外层限定词时，同步剥掉规范拼写
             *           前导的 const 与 volatile 记号，使模板形参值传递的
             *           const T 与 T 落到同一骨架。
             */
            void append_unexposed(CXType can, bool strip_top_cv)
            {
                out_.append("U:");
                const Str spelling{api().clang_getTypeSpelling(can)};
                const std::vector<std::string_view> tokens =
                    cg::util::cpplex::tokenize(spelling.view());
                std::size_t begin = 0;
                if (strip_top_cv
                    && (api().clang_isConstQualifiedType(can) != 0
                        || api().clang_isVolatileQualifiedType(can) != 0))
                {
                    while (begin < tokens.size()
                           && (tokens[begin] == "const"
                               || tokens[begin] == "volatile"))
                    {
                        ++begin;
                    }
                }
                out_.append(
                    cg::util::cpplex::join_tokens(
                        std::span{tokens}.subspan(begin)));
            }

            /**
             * @brief 从函数类型规范拼写末尾提取 const 与 volatile 限定。
             *
             * @internal 按记号逆向跳过尾部的异常说明与引用限定，再收集
             *           const 与 volatile，避免不同限定成员函数指针撞键。
             */
            void append_fn_trailing_cv(std::string_view spelling)
            {
                const std::vector<std::string_view> tokens =
                    cg::util::cpplex::tokenize(spelling);
                std::size_t end = tokens.size();
                if (end >= 3 && tokens[end - 1] == ")")
                {
                    int         depth = 0;
                    std::size_t idx = end;
                    while (idx > 0)
                    {
                        --idx;
                        if (tokens[idx] == ")")
                        {
                            ++depth;
                        }
                        else if (tokens[idx] == "(")
                        {
                            --depth;
                            if (depth == 0)
                            {
                                break;
                            }
                        }
                    }
                    if (depth == 0 && idx > 0
                        && (tokens[idx - 1] == "noexcept"
                            || tokens[idx - 1] == "throw"))
                    {
                        end = idx - 1;
                    }
                }
                if (end > 0 && tokens[end - 1] == "noexcept")
                {
                    --end;
                }
                if (end > 0
                    && (tokens[end - 1] == "&" || tokens[end - 1] == "&&"))
                {
                    --end;
                }
                bool has_const = false;
                bool has_volatile = false;
                while (end > 0)
                {
                    if (tokens[end - 1] == "const")
                    {
                        has_const = true;
                        --end;
                    }
                    else if (tokens[end - 1] == "volatile")
                    {
                        has_volatile = true;
                        --end;
                    }
                    else
                    {
                        break;
                    }
                }
                if (has_const)
                {
                    out_.append(";C");
                }
                if (has_volatile)
                {
                    out_.append(";V");
                }
            }

            std::string out_;
        };

    } // namespace detail

    /**
     * @brief 函数型游标的参数类型骨架串（按序，专供签名身份哈希）。
     *
     * 按规范类型结构递归编码并剥除形参最外层的 const 与 volatile，使同一声明
     * 在 C 与 C++ 翻译单元、不同命名空间别名或类型别名写法下产出一致的签名
     * 哈希；非函数游标与无参函数返回空向量。
     */
    [[nodiscard]]
    auto arg_type_skeletons(const CXCursor& c) -> std::vector<std::string>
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
            detail::SkeletonEncoder encoder;
            encoder.encode(
                detail::api().clang_getArgType(t, static_cast<unsigned>(i)),
                0,
                true);
            out.push_back(std::move(encoder).take());
        }
        return out;
    }

    /**
     * @brief 表达式静态类型的 canonical 拼写（不剥层）。
     *
     * @internal 重载归属判定：模板上下文的调用点实参（T/T&/T* 等）
     * canonical 含 "type-parameter-"（依赖类型，C++ 标识符不含 '-' 不可
     * 伪造——与既有判据族同源）；无效类型返回空串。
     */
    [[nodiscard]]
    auto canonical_type_spelling(const CXCursor& c) -> std::string
    {
        CXType t = detail::api().clang_getCursorType(c);
        if (t.kind == CXType_Invalid)
        {
            return {};
        }
        t = detail::api().clang_getCanonicalType(t);
        if (t.kind == CXType_Invalid)
        {
            return {};
        }
        return Str{detail::api().clang_getTypeSpelling(t)}.std_str();
    }

    /** @brief 游标声明类型的规范形状（剥 typedef/auto）。 */
    [[nodiscard]]
    auto canonical_type_class(const CXCursor& c) -> TypeClass
    {
        const CXType t = detail::api().clang_getCursorType(c);
        return detail::classify_type(detail::api().clang_getCanonicalType(t));
    }

    /**
     * @brief 函数型游标结果类型的形状（不剥 typedef——依赖名的引用在
     *        canonical 化时会折叠成 Unexposed，raw kind 才保得住引用位）。
     *
     * @internal 非函数游标为 Invalid。消费方：透明转发函数判据的引用
     *           返回证据（模板转发器的 `T&&` raw kind 是 RValueReference，
     *           表达式侧的 cast 类型则已被依赖糖折叠，不可用）。
     */
    [[nodiscard]]
    auto result_type_class(const CXCursor& c) -> TypeClass
    {
        return detail::classify_type(
            detail::api().clang_getCursorResultType(c));
    }

    /**
     * @brief 游标声明类型的规范拼写，先剥 layers 层指针。
     *
     * 层数不足（中途遇到非指针/Invalid）为 nullopt；返回的拼写来自规范
     * 类型，模板形参呈现为 "type-parameter-`<depth>`-`<index>`" 标记
     * （detail::canonical_peeled_spelling 的判别语义）。
     */
    [[nodiscard]]
    auto canonical_pointee_spelling(const CXCursor& c, int layers)
        -> std::optional<std::string>
    {
        return detail::canonical_peeled_spelling(
            detail::api().clang_getCursorType(c),
            layers);
    }

    /** @brief 函数型游标结果类型的同款查询（非函数为 nullopt）。 */
    [[nodiscard]]
    auto canonical_result_pointee_spelling(const CXCursor& c, int layers)
        -> std::optional<std::string>
    {
        return detail::canonical_peeled_spelling(
            detail::api().clang_getCursorResultType(c),
            layers);
    }

    /** @brief 游标类型是否为指针或引用。 */
    [[nodiscard]]
    auto is_pointer_or_reference(const CXCursor& c) -> bool
    {
        const CXType t = detail::api().clang_getCursorType(c);
        return t.kind == CXType_Pointer || t.kind == CXType_LValueReference
               || t.kind == CXType_RValueReference;
    }

    /**
     * @brief 函数游标的结果类型是否为指针/引用。
     *
     * @internal 表达式游标（尤其 CXXOperatorCallExpr）的 `clang_getCursorType`
     * 在 libclang 里可能报成绑定成员函数类型而不是调用结果；判定“调用
     * 返回指针/引用”必须看被调用函数的 result type，否则容器解引用
     * （`operator*`）的静态元素类型会被误当成动态证据。
     */
    [[nodiscard]]
    auto result_is_pointer_or_reference(const CXCursor& c) -> bool
    {
        const CXType t = detail::api().clang_getCursorResultType(c);
        return t.kind == CXType_Pointer || t.kind == CXType_LValueReference
               || t.kind == CXType_RValueReference;
    }

    /** @brief 游标声明类型（剥糖后）的记录/枚举声明游标；否则空游标。 */
    [[nodiscard]]
    auto type_declaration(const CXCursor& c) -> CXCursor
    {
        return detail::declaration_of_type(
            detail::api().clang_getCursorType(c));
    }

    /**
     * @brief 类型别名声明所指的名字声明：底层类型逐层剥掉指针、引用、数组
     *        与 elaborated 关键字这类包装后，问编译器它指的是哪个声明——
     *        记录、枚举或另一个别名；走到另一个别名就停在别名本身。
     *
     * @internal 内建类型、函数类型与模板形参没有声明：
     *           clang_getTypeDeclaration 对它们给回的是种类为 NoDeclFound 的
     *           游标而不是空游标（is_null 不认它），这里按取不到论、返回空
     *           游标。非别名游标的底层类型无效，同样返回空游标。
     */
    [[nodiscard]]
    auto alias_target_declaration(const CXCursor& alias) -> CXCursor
    {
        const CXType t = detail::peel_to_named_type(
            detail::api().clang_getTypedefDeclUnderlyingType(alias));
        if (t.kind != CXType_Record && t.kind != CXType_Enum
            && t.kind != CXType_Typedef)
        {
            return CXCursor{};
        }
        const CXCursor decl = detail::api().clang_getTypeDeclaration(t);
        if (is_null(decl) || decl.kind == CXCursor_NoDeclFound)
        {
            return CXCursor{};
        }
        return decl;
    }

    /** @brief 游标类型所指记录/枚举的声明游标；非指针/引用为空游标。 */
    [[nodiscard]]
    auto pointee_declaration(const CXCursor& c) -> CXCursor
    {
        const CXType t = detail::api().clang_getCursorType(c);
        if (t.kind != CXType_Pointer && t.kind != CXType_LValueReference
            && t.kind != CXType_RValueReference)
        {
            return CXCursor{};
        }
        return detail::declaration_of_type(
            detail::api().clang_getPointeeType(t));
    }

    /** @brief 函数型游标返回类型（剥糖后）的记录/枚举声明；否则空游标。 */
    [[nodiscard]]
    auto result_type_declaration(const CXCursor& c) -> CXCursor
    {
        return detail::declaration_of_type(
            detail::api().clang_getCursorResultType(c));
    }

    /**
     * @brief 游标类型的第 i 个模板实参（剥糖后）的记录/枚举声明；
     *        越界或无记录实参时为空游标。
     */
    [[nodiscard]]
    auto type_template_arg_declaration(const CXCursor& c, int i) -> CXCursor
    {
        if (i < 0)
        {
            return CXCursor{};
        }
        CXType t = detail::api().clang_getCursorType(c);
        int    argc = detail::api().clang_Type_getNumTemplateArguments(t);
        if (argc <= i)
        {
            t = detail::api().clang_getCanonicalType(t);
            argc = detail::api().clang_Type_getNumTemplateArguments(t);
        }
        if (argc <= i)
        {
            return CXCursor{};
        }
        return detail::declaration_of_type(
            detail::api().clang_Type_getTemplateArgumentAsType(
                t,
                static_cast<unsigned>(i)));
    }

    /**
     * @brief 访问 parent 的每个直接子（fn 返回 true 时含其整个子树）。
     *
     * 这是 cg.extract、cg.analysis 与模板实例体走查赖以构建的零分配递归走查
     * 原语。
     */
    template <typename Fn>
    void children(const CXCursor& parent, Fn&& fn)
    {
        using Callback = std::remove_reference_t<Fn>;
        detail::api().clang_visitChildren(
            parent,
            [](CXCursor cursor,
               CXCursor,
               CXClientData data) -> CXChildVisitResult
            {
                auto* callback = static_cast<Callback*>(data);
                return (*callback)(cursor) ? CXChildVisit_Recurse
                                           : CXChildVisit_Continue;
            },
            &fn);
    }

    namespace detail
    {

        /** @brief 引擎打印策略的删除器：交还时经引擎接口释放。 */
        struct PrintingPolicyDeleter
        {
            auto operator()(void* policy) const noexcept -> void
            {
                api().clang_PrintingPolicy_dispose(policy);
            }
        };

        /** @brief 精简输出打印策略的拥有者（析构时交还引擎）。 */
        using PrintingPolicyOwner =
            cg::util::handle::OwnedPtr<void, PrintingPolicyDeleter>;

        /**
         * @brief
         * 在打印文本里基于词法记号序列定位“名字后紧跟一层平衡的尖括号段”，
         *        返回段首左尖括号与段尾右尖括号在原串中的字节下标；找不到时均为
         *        npos。
         *
         * @internal 直接复用 cg::util::cpplex::tokenize 切分打印输出与声明名：
         *           字符字面量、字符串字面量、原始字符串与 `->` 均作为独立记号
         *           天然保护，圆括号与方括号内的 `<` / `>` / `>>` 不计入尖括号
         *           深度；在括号外把嵌套 `>>`
         * 按当前深度拆层闭合。函数类声明要求
         *           实参段后紧跟形参左圆括号并取最后一处（返回类型里可能出现同名
         *           模板）；记录类取第一处。
         */
        [[nodiscard]]
        auto find_angle_args(
            std::string_view text,
            std::string_view name,
            bool function_like) -> std::pair<std::size_t, std::size_t>
        {
            constexpr auto                      npos = std::string_view::npos;
            std::pair<std::size_t, std::size_t> found{npos, npos};
            const std::vector<std::string_view> tokens =
                cg::util::cpplex::tokenize(text);
            const std::vector<std::string_view> name_tokens =
                cg::util::cpplex::tokenize(name);
            if (tokens.empty() || name_tokens.empty()
                || name_tokens.size() + 2 > tokens.size())
            {
                return found;
            }
            const std::size_t name_len = name_tokens.size();
            for (std::size_t i = 0; i + name_len < tokens.size(); ++i)
            {
                bool matched = true;
                for (std::size_t k = 0; k < name_len; ++k)
                {
                    if (tokens[i + k] != name_tokens[k])
                    {
                        matched = false;
                        break;
                    }
                }
                const std::size_t open_idx = i + name_len;
                if (!matched || tokens[open_idx] != "<")
                {
                    continue;
                }
                std::size_t angle = 1;
                std::size_t paren = 0;
                std::size_t close_byte = npos;
                std::size_t after_idx = npos;
                bool        clean_close = false;
                for (std::size_t j = open_idx + 1; j < tokens.size(); ++j)
                {
                    const std::string_view tok = tokens[j];
                    if (tok == "(" || tok == "[")
                    {
                        ++paren;
                        continue;
                    }
                    if (tok == ")" || tok == "]")
                    {
                        if (paren == 0)
                        {
                            break;
                        }
                        --paren;
                        continue;
                    }
                    if (paren > 0)
                    {
                        continue;
                    }
                    if (tok == "<")
                    {
                        ++angle;
                    }
                    else if (tok == ">")
                    {
                        --angle;
                        if (angle == 0)
                        {
                            close_byte = static_cast<std::size_t>(
                                tok.data() - text.data());
                            after_idx = j + 1;
                            clean_close = true;
                            break;
                        }
                    }
                    else if (tok == ">>")
                    {
                        if (angle == 1)
                        {
                            angle = 0;
                            close_byte = static_cast<std::size_t>(
                                tok.data() - text.data());
                            after_idx = j;
                            clean_close = false;
                            break;
                        }
                        if (angle == 2)
                        {
                            angle = 0;
                            close_byte = static_cast<std::size_t>(
                                             tok.data() - text.data())
                                         + 1;
                            after_idx = j + 1;
                            clean_close = true;
                            break;
                        }
                        angle -= 2;
                    }
                }
                if (angle != 0 || close_byte == npos)
                {
                    continue;
                }
                if (function_like
                    && (!clean_close || after_idx >= tokens.size()
                        || tokens[after_idx] != "("))
                {
                    continue;
                }
                const std::size_t open_byte = static_cast<std::size_t>(
                    tokens[open_idx].data() - text.data());
                found = {open_byte, close_byte};
                if (!function_like)
                {
                    break;
                }
            }
            return found;
        }

    } // namespace detail

    /**
     * @brief 模板特化声明的模板实参段文字（含两端尖括号）。
     *
     * @internal
     * 取模板实参个数的接口只认普通函数与记录两种游标种类，成员函数模板的
     * 实例恒报负一；打印接口按语义重建声明，模板实参齐全。这里用精简输出
     * 的打印策略取声明头（不带函数体），再按“名字后紧跟一层平衡的尖括号”
     * 截出实参段。说明符抑制位不能开：开了会把实参里的记录类型名整个抹掉。
     *
     * @param spec          模板特化声明游标。
     * @param name          声明名字的游标拼写。
     * @param function_like 函数类声明传真（实参段之后必须紧跟形参左圆括号）。
     * @return 截到的实参段；打印文本里没有该形态时返回空串。
     */
    [[nodiscard]]
    auto printed_template_args(
        const CXCursor&  spec,
        std::string_view name,
        bool             function_like) -> std::string
    {
        const detail::PrintingPolicyOwner policy =
            detail::PrintingPolicyOwner::adopt(
                detail::api().clang_getCursorPrintingPolicy(spec));
        detail::api().clang_PrintingPolicy_setProperty(
            policy.get(),
            CXPrintingPolicy_TerseOutput,
            1);
        const Str printed{
            detail::api().clang_getCursorPrettyPrinted(spec, policy.get())};
        const std::string_view text = printed.view();
        const auto [open, close] =
            detail::find_angle_args(text, name, function_like);
        if (open == std::string_view::npos)
        {
            return {};
        }
        return std::string{text.substr(open, close - open + 1)};
    }

    /**
     * @brief 模板特化游标的可读写法：名字后接模板实参段。
     *
     * @internal 显式特化的拼写若已带实参则原样返回；不是特化的游标只有名字。
     *           若游标自身是函数模板或类模板的特化、但精简打印仍取不到实参段，
     *           则在名字末尾拼上由实例唯一编号算出的短鉴别串 `<#xxxxxxxx>`，
     *           确保不同实例绝不退化成重名；类模板普通成员函数（其模板实参在
     *           外围类特化上）不拼额外鉴别串。
     */
    [[nodiscard]]
    auto instance_spelling(const CXCursor& c) -> std::string
    {
        std::string name = spelling(c);
        if (name.find('<') != std::string::npos)
        {
            return name;
        }
        const CXCursor spec = specialized_template(c);
        if (is_null(spec))
        {
            return name;
        }
        const std::string args =
            printed_template_args(c, name, is_callable_decl_kind(kind(c)));
        if (!args.empty())
        {
            name += args;
            return name;
        }
        const CXCursorKind sk = kind(spec);
        const bool         own_template =
            sk == CXCursor_FunctionTemplate || sk == CXCursor_ClassTemplate
            || sk == CXCursor_ClassTemplatePartialSpecialization;
        if (own_template)
        {
            const std::string inst_usr = usr(c);
            if (!inst_usr.empty())
            {
                const auto tag = static_cast<std::uint32_t>(
                    cg::util::xxhash::hash64(inst_usr));
                name += std::format("<#{:08x}>", tag);
            }
        }
        return name;
    }
} // namespace cg::clang
