/**
 * @module cg.analysis.collect.cursor
 *
 * @brief 走查器继承链的游标与键层：表达式与游标的基础判读、记录与函数的
 *        键、被调者解析的叶子函数。类 WalkerCursor 继承 WalkerBase。
 */
export module cg.analysis.collect.cursor;

import std;
import cg.util;
import cg.clang.capi.model;
import cg.clang.capi.cursor;
import cg.clang.capi.type;
import cg.clang.capi.instwalk;
import cg.analysis.model;
import cg.analysis.collect.common;
import cg.analysis.collect.base;

export namespace cg::analysis
{

    namespace collect_detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct WalkerCursor : public WalkerBase
        {
            using WalkerBase::WalkerBase;

            /**
             * @brief 被调子式是否显式写了嵌套名限定符（ns:: / Base:: / ::）。
             *
             * @internal 转发到 cg::clang::is_qualified_callee，保证分析层与
             *           抽取层共用唯一实现。
             */
            [[nodiscard]]
            static auto qualified_callee(const CXCursor& callee) -> bool
            {
                return cg::clang::is_qualified_callee(callee);
            }

            /** @brief derived 的基类闭包中是否包含 base（记录 key 相等）。 */
            [[nodiscard]]
            auto derives_from(
                const CXCursor& derived,
                const CXCursor& base,
                int             depth) -> bool;

            /**
             * @brief cast_claim_target 的廉价入口闸：原始 kind 是三种转型
             *        或透明包装（Unexposed/Paren）时才可能有声称。
             *
             * @internal 全库百万级赋值/接收者表达式的早退判定前移——一次
             *           kind 读取替代 unwrap 往返；unwrap 只剥 Unexposed/
             *           Paren 两类包装，其余 kind 经 unwrap 后必非转型，
             *           闸上跳过与函数内判空逐字节同值。
             */
            [[nodiscard]]
            static auto cast_claim_shape(CXCursorKind k) -> bool
            {
                switch (k)
                {
                case CXCursor_CXXStaticCastExpr:
                case CXCursor_CXXReinterpretCastExpr:
                case CXCursor_CStyleCastExpr:
                case CXCursor_UnexposedExpr:
                case CXCursor_ParenExpr:
                    return true;
                default:
                    return false;
                }
            }

            /**
             * @brief 构造调用是否显式智能指针类型（unique_ptr/shared_ptr）。
             *
             * @internal 两名是 std 公开类型（已批名单），按全词匹配：子串
             * 形态会误中名字里恰好内嵌该子串的任意自定义类型。拼写中它们
             * 必以独立词出现（前邻 `::`、后邻 `<`），全词不改变既批命中。
             */
            [[nodiscard]]
            static auto is_smart_pointer_construction(const CXCursor& e) -> bool
            {
                const std::string ty = cg::clang::type_spelling(e);
                return spelling_has_word(ty, "unique_ptr")
                       || spelling_has_word(ty, "shared_ptr");
            }

            /** @brief 字符是否标识符字符（字母、数字或下划线）。
             */
            [[nodiscard]]
            static auto is_identifier_char(char c) -> bool
            {
                return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
            }

            /** @brief 类型拼写里是否以独立词的形式含有 word：每次出现的
             *        前邻与后邻字符都不是标识符字符。
             */
            [[nodiscard]]
            static auto spelling_has_word(
                std::string_view ty,
                std::string_view word) -> bool
            {
                for (std::size_t pos = ty.find(word); pos != std::string::npos;
                     pos = ty.find(word, pos + 1))
                {
                    if ((pos == 0 || !is_identifier_char(ty[pos - 1]))
                        && (pos + word.size() == ty.size()
                            || !is_identifier_char(ty[pos + word.size()])))
                    {
                        return true;
                    }
                }
                return false;
            }

            /**
             * @brief "type-parameter-0-`<i>`" 核心拼写 -> own 下标 i；否则 -1。
             *
             * @internal 深度非 0（成员模板形参）与下标越界都拒；own_count 是类
             * 主模板直接 TemplateTypeParameter 子节点数（按序即下标）。
             */
            [[nodiscard]]
            static auto own_tp_index(const std::string& spelling, int own_count)
                -> int
            {
                constexpr std::string_view PREFIX = "type-parameter-0-";
                if (!spelling.starts_with(PREFIX))
                {
                    return -1;
                }
                int index = 0;
                for (const char ch :
                     std::string_view{spelling}.substr(PREFIX.size()))
                {
                    if (ch < '0' || ch > '9' || index > 8)
                    {
                        return -1; // 非数字尾巴（const 限定/依赖糖）拒
                    }
                    index = index * 10 + (ch - '0');
                }
                return index < own_count ? index : -1;
            }

            /** @brief 方法/构造归一到模板 pattern 成员（特化 -> pattern）。 */
            [[nodiscard]]
            static auto pattern_function_of(const CXCursor& fn) -> CXCursor
            {
                CXCursor pm = cg::clang::specialized_template(fn);
                if (is_invalid_cursor(pm) || cg::clang::is_null(pm))
                {
                    return fn;
                }
                return pm;
            }

            /** @brief 记录声明游标的 pattern 归一（特化 -> 主模板）。 */
            [[nodiscard]]
            static auto normalize_record_decl(const CXCursor& decl) -> CXCursor
            {
                const CXCursor primary = cg::clang::specialized_template(decl);
                if (cg::clang::is_null(primary) || is_invalid_cursor(primary)
                    || !cg::clang::is_record_kind(cg::clang::kind(primary)))
                {
                    return decl;
                }
                return primary;
            }

            /**
             * @brief 变量的声明类型是否 std 容器表内类模板特化（名单法）。
             *
             * @internal 特化声明拼写可能带模板实参（剥 '<' 尾巴）；先归一到
             * 主模板名再查表。项目内同名自定义类会被误判——名单法的既定
             * 已批边界（与 dlopen 系统名单同类），最坏多一个空元素槽行。
             */
            [[nodiscard]]
            auto is_std_container(const CXCursor& var) -> bool
            {
                const CXCursor decl = cg::clang::type_declaration(var);
                if (cg::clang::is_null(decl)
                    || !cg::clang::is_record_kind(cg::clang::kind(decl)))
                {
                    return false;
                }
                std::string    name = cg::clang::spelling(decl);
                const CXCursor primary = cg::clang::specialized_template(decl);
                if (!cg::clang::is_null(primary) && !is_invalid_cursor(primary)
                    && cg::clang::is_record_kind(cg::clang::kind(primary)))
                {
                    name = cg::clang::spelling(primary);
                }
                const std::size_t lt = name.find('<');
                if (lt != std::string::npos)
                {
                    name.resize(lt);
                }
                return std::ranges::find(STD_CONTAINERS, name)
                       != std::end(STD_CONTAINERS);
            }

            /**
             * @brief 容器变量的元素记录 key（声明期，只进 static_types）。
             *
             * @internal 元素类型 = 第 0 模板实参剥糖（declaration_of_type 剥
             * 指针/引用/typedef：vector<I*> 直接给 I 的声明）。智能指针元素
             * 剥壳用单一判据（零名字红线）：元素类模板 pattern 直属
             * operator-> 的结果 canonical 剥一层含 "type-parameter-" 标记
             * （canonical_result_pointee_spelling；libc++ shared_ptr 的
             * '__remove_extent(type-parameter-0-0) *' 与自研壳的
             * 'type-parameter-0-0 *' 同判命中，容器无 operator-> 天然排除），
             * 元素记录 = 壳特化的第 0 模板实参。fallback（漏收方向）：元素是
             * 嵌套容器（std 外记录，key 空）、int 等非记录、壳 pattern 不可见
             * （系统头过滤）。
             */
            [[nodiscard]]
            auto container_elem_key(const CXCursor& var) -> std::string;

            /** @brief 元素槽登记
             * key（声明期闸门：写集/拷贝流/链接行据此放行）。 */
            [[nodiscard]]
            static auto elem_slot_key(
                std::string_view owner,
                std::string_view var) -> std::string
            {
                return cg::util::compose_key(owner, var);
            }

            /**
             * @brief 容器元素是否可调用形态（函数指针 / std::function）。
             *
             * @internal 判据走声明类型拼写（contains），规范拼写兜底别名：
             *           "(*)" 覆盖裸函数指针元素（vector<void(*)()>），
             *           "function<" 覆盖 std::function 元素（拼写含模板形
             *           态）。拼写判据在此是闸门放行（只多放行证据流、不产
             *           类型），宁可稍宽。
             */
            [[nodiscard]]
            static auto container_elem_is_callable(const CXCursor& var) -> bool
            {
                const std::string sp = cg::clang::type_spelling(var);
                if (sp.find("(*)") != std::string::npos
                    || sp.find("function<") != std::string::npos)
                {
                    return true;
                }
                const std::string canonical =
                    cg::clang::canonical_type_spelling(var);
                return canonical.find("function<") != std::string::npos
                       || canonical.find("(*") != std::string::npos;
            }

            /**
             * @brief LHS 是否为字段写入（`this->field` / 隐式 this /
             * `obj.field`）。
             *
             * @internal 字段槽的所有者是声明该字段的记录，与访问方式无关：
             * 显式 this、隐式 this、显式对象一律按 FieldDecl 的语义父记录
             * 归槽，`obj.field` 因此能与 `obj.field->f()` 的接收者对同一槽。
             */
            [[nodiscard]]
            auto field_target_of(const CXCursor& e) -> FieldTarget
            {
                const CXCursor cur = unwrap_expr(e);
                if (cg::clang::kind(cur) != CXCursor_MemberRefExpr)
                {
                    return {};
                }
                const CXCursor field = cg::clang::referenced(cur);
                if (cg::clang::is_null(field))
                {
                    return {};
                }
                const std::string owner =
                    record_key_of_decl(cg::clang::semantic_parent(field));
                return {.name = cg::clang::spelling(cur), .owner_key = owner};
            }

            /**
             * @brief 声明所属的最近函数体游标（语义父级链上溯至函数族 kind）。
             *
             * @internal 局部变量/形参一步即达其函数；lambda 体内声明的上溯止
             *           于其调用运算符（CXXMethod），局部类内声明经类声明再一
             *           步到达。链上无函数族宿主（全局/成员/命名空间级声明）
             *           或上溯越界（深嵌套防御上限 8）返回空游标——调用方把
             *           空游标视为"无函数宿主"，不属跨函数体形态。
             */
            [[nodiscard]]
            static auto owning_function_of(const CXCursor& decl) -> CXCursor
            {
                CXCursor cur = cg::clang::semantic_parent(decl);
                for (int depth = 0; depth < 8 && !cg::clang::is_null(cur)
                                    && !is_invalid_cursor(cur);
                     ++depth)
                {
                    switch (cg::clang::kind(cur))
                    {
                    case CXCursor_FunctionDecl:
                    case CXCursor_FunctionTemplate:
                    case CXCursor_CXXMethod:
                    case CXCursor_Constructor:
                    case CXCursor_Destructor:
                    case CXCursor_ConversionFunction:
                        return cur;
                    default:
                        cur = cg::clang::semantic_parent(cur);
                        break;
                    }
                }
                return CXCursor{};
            }

            /**
             * @brief 游标类型指向的一级 record 判定（deref 穿透判据）。
             *
             * @internal 类型是指向 record 的指针/引用且 pointee 声明是
             * Struct/Class（二级指针 pointee 是指针、int* pointee 是内建、函数
             * 指针 pointee 是函数声明，全部天然排除）。判定纯类型形状，零项目
             * 命名。
             */
            [[nodiscard]]
            static auto pointee_is_record(const CXCursor& c) -> bool
            {
                const CXCursor decl = cg::clang::pointee_declaration(c);
                if (cg::clang::is_null(decl) || is_invalid_cursor(decl))
                {
                    return false;
                }
                const CXCursorKind dk = cg::clang::kind(decl);
                return dk == CXCursor_StructDecl || dk == CXCursor_ClassDecl;
            }

            /**
             * @brief 全局/命名空间级变量声明 -> 跨函数槽域 key。
             *
             * @internal 全局容器（handlers["k"]=&f 注册表形态）的元素槽
             * 域。局部容器槽以函数域为 owner（跨不了函数）；全局变量的槽域
             * 用 `variable||name|file`（与 extract 的全局变量符号 key 同源形
             * 态——消费端只作 map 键用，不需要符号解析，但保持同源便于对账）。
             * 局部/形参（语义父是函数）返回空 = 仍走函数域。
             */
            [[nodiscard]]
            auto global_var_key_of(const CXCursor& var) -> std::string
            {
                const CXCursor     parent = cg::clang::semantic_parent(var);
                const CXCursorKind pk = cg::clang::kind(parent);
                if (pk == CXCursor_FunctionDecl || pk == CXCursor_CXXMethod
                    || pk == CXCursor_Constructor || pk == CXCursor_Destructor
                    || pk == CXCursor_FunctionTemplate)
                {
                    return {};
                }
                const std::string nm = cg::clang::spelling(var);
                if (nm.empty())
                {
                    return {};
                }
                return std::format(
                    "variable||{}|{}",
                    nm,
                    norm(cg::clang::location(var)));
            }

            /** @brief 函数引用 -> MethodRef。 */
            [[nodiscard]]
            static auto method_ref_of(const CXCursor& fn) -> MethodRef
            {
                MethodRef m;
                m.name = cg::clang::spelling(fn);
                m.ns = ns_path_of(fn);
                m.parent = parent_record_name(fn);
                m.sig_hash = sig_hash_of(cg::clang::arg_type_skeletons(fn));
                m.const_method = cg::clang::is_const_method(fn);
                return m;
            }

            /** @brief 是否运算符调用（容器遍历/智能指针包装，不是动态派发）。
             */
            [[nodiscard]]
            static auto is_operator_call(const CXCursor& e) -> bool
            {
                const CXCursor ref = cg::clang::referenced(e);
                return !cg::clang::is_null(ref)
                       && cg::clang::spelling(ref).starts_with("operator");
            }

            /**
             * @brief 被引用目标是否为成员运算符方法（拼写以 operator 开头的
             *        CXXMethod）。
             *
             * @internal 与 is_operator_call 的差别在自由运算符函数：调用
             *           实参证据与转发证据只拦成员运算符，自由运算符仍是
             *           普通被调者，共享判据只留这一份成员版。
             */
            [[nodiscard]]
            static auto is_member_operator_ref(const CXCursor& ref) -> bool
            {
                return !cg::clang::is_null(ref)
                       && cg::clang::kind(ref) == CXCursor_CXXMethod
                       && cg::clang::spelling(ref).starts_with("operator");
            }

            /**
             * @brief 递归找函数体的唯一 ReturnStmt 值表达式；多/零 return 或值
             *        缺失为假（>1 提前停）。
             */
            [[nodiscard]]
            static auto sole_return_value(
                const CXCursor& node,
                CXCursor*       value,
                int*            count) -> bool;

            /**
             * @brief
             * 声明的初始化表达式：最后一个表达式子（跳过类型/属性引用）。
             *
             * @internal local_var 的三处初始化消费（fn_target 种子 / 容器元素
             *           继承 / 拷贝流与 hint_from_expr）共用同一“倒序跳过
             *           TypeRef/TemplateRef/NamespaceRef/AnnotateAttr/
             *           OverloadCandidate，取首个表达式子”的骨架。
             */
            [[nodiscard]]
            std::optional<CXCursor> init_expr_of(const CXCursor& c)
            {
                const std::vector<CXCursor> kids = direct_children(c);
                for (auto it = kids.rbegin(); it != kids.rend(); ++it)
                {
                    const CXCursorKind k = cg::clang::kind(*it);
                    if (k == CXCursor_TypeRef || k == CXCursor_TemplateRef
                        || k == CXCursor_NamespaceRef
                        || k == CXCursor_AnnotateAttr
                        || k == CXCursor_OverloadCandidate)
                    {
                        continue;
                    }
                    return *it;
                }
                return std::nullopt;
            }

            /** @brief 调用是否经由成员指针（`(p->*pmf)()` / `(o.*pmf)()`）。 */
            [[nodiscard]]
            static auto is_member_pointer_call(const CXCursor& call) -> bool
            {
                const std::vector<CXCursor> kids = direct_children(call);
                if (kids.empty())
                {
                    return false;
                }
                const CXCursor callee = unwrap_expr(kids.front());
                if (cg::clang::kind(callee) != CXCursor_BinaryOperator)
                {
                    return false;
                }
                for (const std::string& tok :
                     cg::clang::token_spellings(callee))
                {
                    if (tok == "->*" || tok == ".*")
                    {
                        return true;
                    }
                }
                return false;
            }

            /**
             * @brief 被调用表达式本身是一次调用（`a[0]()` / `get()()`）。
             *
             * @internal libclang 把被调用表达式（operator[] 的
             * CXXOperatorCallExpr 或普通嵌套 CallExpr）放在直接子游标首位。
             * 外层调用的目标由该表达式的求值结果（函数指针/可调用对象）
             * 决定，不能把内层被调用者当成外层的直接 callee。
             */
            [[nodiscard]]
            static auto callee_is_call(const CXCursor& call) -> bool
            {
                const std::vector<CXCursor> kids = direct_children(call);
                if (kids.empty())
                {
                    return false;
                }
                return cg::clang::kind(unwrap_expr(kids.front()))
                       == CXCursor_CallExpr;
            }

            /**
             * @brief 成员函数指针调用：(obj.*pmf)() / (this->*pmf)()。
             *
             * @internal 被调表达式经 ParenExpr 剥到 BO_PtrMemD/I，槽锚点 = 右
             *           操作数（成员引用=字段槽 / DeclRef=局部变量）。
             */
            void resolve_ptr_member_call(
                CallSiteRec&    rec,
                const CXCursor& callee);

            /**
             * @brief 被调是本函数形参时的形参序号（callee_param 槽锚点）。
             */
            void resolve_callee_param(
                CallSiteRec&    rec,
                const CXCursor& callee,
                const CXCursor& fn_decl);

            /**
             * @brief 调用表达式是否为未实例化模板里未解析的运算符调用。
             *
             * @internal 依赖重载运算符在 libclang 里暴露为首个操作数是形参
             *           的 CallExpr，子游标含指向重载集的运算符引用；operator()
             *           是函数对象调用，不在此列。命中即按运算符调用处理，
             *           不作为间接调用站点采集。
             */
            [[nodiscard]]
            static auto is_unresolved_dependent_operator(const CXCursor& call)
                -> bool;

            /**
             * @brief 调用是否位于不求值上下文（decltype、sizeof/alignof、
             *        static_assert、requires 等），且位于给定函数体内。
             *
             * @internal 沿给定函数游标的语法树找到目标调用并累计上下文：
             *           类型别名/静态断言/requires 的子树、sizeof/alignof 的
             *           操作数（libclang 对这两者给出 UnaryExpr 或
             *           UnaryOperator 游标）、模板实参引用子、声明名之前或
             *           函数体之前的声明区均按不求值处理；目标找不到时返回
             *           false（维持既有判断）。
             */
            [[nodiscard]]
            static auto is_unevaluated_call(
                const CXCursor& root_fn,
                const CXCursor& call) -> bool;

            /**
             * @brief operator() 成员调用是否落在非模板且非依赖类型的对象上。
             *
             * @internal 只接受类模板特化或依赖类型形参上的 operator()
             * 成员调用； 具体类的 operator() 重载（含取子区域等对象调用形态）
             *           返回 true，按运算符调用处理，不进入形参调用站点。
             */
            [[nodiscard]]
            static auto operator_call_on_concrete_object(
                const CXCursor& call,
                const CXCursor& callee) -> bool;

            /** @brief 两个源位置是否同文件且 lhs 在 rhs 之前。 */
            [[nodiscard]]
            static auto source_location_before(
                const cg::clang::SourceLocation& lhs,
                const cg::clang::SourceLocation& rhs) -> bool;

            /** @brief 函数类游标种类判定（含 lambda 与构造函数）。 */
            [[nodiscard]]
            static auto is_function_node_kind(CXCursorKind k) -> bool;

            /** @brief 函数节点直接子游标是否处于不求值区（声明区）。 */
            [[nodiscard]]
            static auto function_child_unevaluated(
                CXCursorKind    fn_kind,
                const CXCursor& child) -> bool;

            /** @brief 递归查目标调用的不求值上下文。 */
            [[nodiscard]]
            static auto call_context_in(
                const CXCursor& node,
                const CXCursor& target,
                bool            uneval) -> bool;

            /** @brief 两个游标种类与源区间是否一致（游标身份兜底）。 */
            [[nodiscard]]
            static auto same_cursor_span(
                const CXCursor& lhs,
                const CXCursor& rhs) -> bool;

            /** @brief 游标声明类型是否为依赖类型（模板形参标记出现在顶层
             *        或嵌套模板实参中）。 */
            [[nodiscard]]
            static auto cursor_type_is_dependent(const CXCursor& c) -> bool;

            /** @brief 游标声明类型是否为类模板特化。 */
            [[nodiscard]]
            static auto declaration_is_template_specialization(
                const CXCursor& c) -> bool;

            /** @brief 方法所属类是否类模板（特化或主模板）。 */
            [[nodiscard]]
            static auto method_class_is_template_specialization(
                const CXCursor& method) -> bool;

            /**
             * @brief 实参只记槽锚点：四个平行数组同位写入空类型集、槽名、
             *        空调用键、空目标。
             *
             * @internal 槽名编码与 ref_var_name 同规则——owner_key 为空用
             * 裸名，非空用 @fld 字段描述符（encode_field_slot）。
             */
            void push_slot_anchor(
                CallSiteRec&       rec,
                const std::string& var,
                const std::string& owner_key)
            {
                rec.arg_types.push_back({});
                rec.arg_vars.push_back(
                    owner_key.empty() ? var
                                      : encode_field_slot(owner_key, var));
                rec.arg_call_keys.push_back({});
                rec.arg_targets.push_back({});
            }

            /** @brief 函数型游标的形参序列（按声明序）。 */
            [[nodiscard]]
            static auto param_decls_of(const CXCursor& fn)
                -> std::vector<CXCursor>
            {
                std::vector<CXCursor> params;
                for_each_child(
                    fn,
                    [&](const CXCursor& ch)
                    {
                        if (cg::clang::kind(ch) == CXCursor_ParmDecl)
                        {
                            params.push_back(ch);
                        }
                    });
                return params;
            }

            /** @brief 记录直属成员是否含纯虚方法（接口性判据，零名字）。 */
            [[nodiscard]]
            static auto has_pure_virtual_member(const CXCursor& record) -> bool
            {
                bool pure = false;
                for_each_child(
                    record,
                    [&](const CXCursor& ch)
                    {
                        if (pure)
                        {
                            return;
                        }
                        if (cg::clang::kind(ch) == CXCursor_CXXMethod
                            && cg::clang::is_pure_virtual(ch))
                        {
                            pure = true;
                        }
                    });
                return pure;
            }

            /**
             * @brief 形参是否 P** / P*& 出参方向（canonical 恰两层可剥指针
             *        且最深 pointee 是记录）。
             *
             * @internal 签名方向闸：两层剥得开、第三层剥不开定深度；
             *           pointee_declaration 剥到底取记录声明。值形参/一级
             *           指针/三级指针/内建 pointee 全部拒绝（试点实测：无
             *           闸 33% 误判、双指针出参方向闸后 0）。
             */
            [[nodiscard]]
            static auto param_out_direction_record(const CXCursor& p)
                -> CXCursor
            {
                if (!cg::clang::canonical_pointee_spelling(p, 2).has_value()
                    || cg::clang::canonical_pointee_spelling(p, 3).has_value())
                {
                    return CXCursor{};
                }
                const CXCursor rec = cg::clang::pointee_declaration(p);
                if (cg::clang::is_null(rec) || is_invalid_cursor(rec)
                    || !cg::clang::is_record_kind(cg::clang::kind(rec)))
                {
                    return CXCursor{};
                }
                return rec;
            }

            /**
             * @brief 函数形 ParmDecl 的稳定 key（定义优先，取址 seed 同源）。
             */
            [[nodiscard]]
            auto function_decl_key(const CXCursor& fn) -> std::string
            {
                CXCursor       key_src = fn;
                const CXCursor def = cg::clang::definition_of(fn);
                if (!cg::clang::is_null(def) && !is_invalid_cursor(def))
                {
                    key_src = def;
                }
                return function_key_of(
                    key_src,
                    norm(cg::clang::location(key_src)));
            }

            /**
             * @brief lambda 表达式的 operator() 符号登记（TU 内去重）。
             *
             * @internal key 由位置唯一化（`operator()@L<file>:<line>:<col>`），
             *           签名哈希 0——它只作 indirect 目标标识，不参与签名匹配。
             */
            [[nodiscard]]
            auto lambda_key_of(const cg::clang::SourceLocation& loc)
                -> std::string
            {
                const std::string file = norm(loc);
                const std::string name =
                    std::format("operator()@L{}:{}", file, loc.line);
                const std::string key =
                    make_function_key("function", "", name, file, 0, false);
                if (lambda_seen_.insert(key).second)
                {
                    out.lambda_symbols.push_back(
                        {.key = key,
                         .name = name,
                         .file = file,
                         .line = static_cast<int>(loc.line),
                         .col = static_cast<int>(loc.column)});
                }
                return key;
            }
        };

        auto WalkerCursor::derives_from(
            const CXCursor& derived,
            const CXCursor& base,
            int             depth) -> bool
        {
            if (depth > 8 || cg::clang::is_null(derived)
                || cg::clang::is_null(base))
            {
                return false;
            }
            const std::string derived_key = record_key_of_decl(derived);
            const std::string base_key = record_key_of_decl(base);
            if (derived_key.empty() || base_key.empty())
            {
                return false; // 项目外类型无法证明，宁可不猜
            }
            if (derived_key == base_key)
            {
                return true;
            }
            bool found = false;
            for_each_child(
                derived,
                [&](const CXCursor& kid)
                {
                    if (found
                        || cg::clang::kind(kid) != CXCursor_CXXBaseSpecifier)
                    {
                        return;
                    }
                    const CXCursor base_decl = cg::clang::type_declaration(kid);
                    if (derives_from(base_decl, base, depth + 1))
                    {
                        found = true;
                    }
                });
            return found;
        }

        auto WalkerCursor::container_elem_key(const CXCursor& var)
            -> std::string
        {
            const CXCursor elem =
                cg::clang::type_template_arg_declaration(var, 0);
            if (cg::clang::is_null(elem)
                || !cg::clang::is_record_kind(cg::clang::kind(elem)))
            {
                return {};
            }
            const CXCursor pattern = cg::clang::specialized_template(elem);
            if (!cg::clang::is_null(pattern) && !is_invalid_cursor(pattern)
                && cg::clang::kind(pattern) == CXCursor_ClassTemplate)
            {
                bool        shell_hit = false;
                std::string shell_key;
                for_each_child(
                    pattern,
                    [&](const CXCursor& ch)
                    {
                        if (shell_hit)
                        {
                            return; // 已命中：找到即停
                        }
                        const CXCursorKind k = cg::clang::kind(ch);
                        if ((k != CXCursor_CXXMethod
                             && k != CXCursor_FunctionTemplate)
                            || cg::clang::spelling(ch) != "operator->")
                        {
                            return;
                        }
                        if (const auto pointee =
                                cg::clang::canonical_result_pointee_spelling(
                                    ch,
                                    1);
                            pointee
                            && pointee->find("type-parameter-")
                                   != std::string::npos)
                        {
                            const CXCursor inner =
                                cg::clang::type_template_arg_declaration(
                                    elem,
                                    0);
                            shell_key = cg::clang::is_null(inner)
                                            ? std::string{}
                                            : record_key_of_decl(inner);
                            shell_hit = true;
                        }
                    });
                if (shell_hit)
                {
                    return shell_key;
                }
            }
            return record_key_of_decl(elem);
        }

        auto WalkerCursor::sole_return_value(
            const CXCursor& node,
            CXCursor*       value,
            int*            count) -> bool
        {
            bool ok = true;
            for_each_child(
                node,
                [&](const CXCursor& ch)
                {
                    if (!ok)
                    {
                        return; // 已判多 return：短路（找到即停的递归形态）
                    }
                    if (cg::clang::kind(ch) == CXCursor_ReturnStmt)
                    {
                        if (++(*count) > 1)
                        {
                            ok = false;
                            return;
                        }
                        // 逐子覆盖：最终 *value = return 的最后一个直接子。
                        for_each_child(
                            ch,
                            [&](const CXCursor& rc) { *value = rc; });
                        return;
                    }
                    if (!sole_return_value(ch, value, count))
                    {
                        ok = false;
                    }
                });
            return ok;
        }

        void WalkerCursor::resolve_ptr_member_call(
            CallSiteRec&    rec,
            const CXCursor& callee)
        {
            if (cg::clang::kind(callee) != CXCursor_BinaryOperator)
            {
                return;
            }
            const std::vector<std::string> ptoks =
                cg::clang::token_spellings(callee);
            const bool ptr_mem =
                std::ranges::find(ptoks, "->*") != ptoks.end()
                || std::ranges::find(ptoks, ".*") != ptoks.end();
            if (!ptr_mem)
            {
                return;
            }
            const std::vector<CXCursor> bk = direct_children(callee);
            if (bk.size() < 2)
            {
                return;
            }
            const CXCursor member = unwrap_expr(bk.back());
            if (cg::clang::kind(member) == CXCursor_MemberRefExpr)
            {
                rec.callee_expr = cg::clang::spelling(member);
                const CXCursor field = cg::clang::referenced(member);
                if (!cg::clang::is_null(field)
                    && cg::clang::kind(field) == CXCursor_FieldDecl)
                {
                    rec.receiver_owner_key =
                        record_key_of_decl(cg::clang::semantic_parent(field));
                }
            }
            else if (cg::clang::kind(member) == CXCursor_DeclRefExpr)
            {
                rec.callee_expr = cg::clang::spelling(member);
            }
        }

        void WalkerCursor::resolve_callee_param(
            CallSiteRec&    rec,
            const CXCursor& callee,
            const CXCursor& fn_decl)
        {
            if (cg::clang::kind(callee) != CXCursor_DeclRefExpr
                || cg::clang::is_null(fn_decl))
            {
                return;
            }
            const CXCursor ref = cg::clang::referenced(callee);
            if (cg::clang::kind(ref) != CXCursor_ParmDecl)
            {
                return;
            }
            // 找到即停的守卫省略：equal_cursors 对同一 ParmDecl 只命中一次
            // （重复扫描只多付一次比较，无行为差异）。
            int ordinal = 0;
            for_each_child(
                fn_decl,
                [&](const CXCursor& ch)
                {
                    if (cg::clang::kind(ch) == CXCursor_ParmDecl)
                    {
                        if (cg::clang::equal_cursors(ch, ref))
                        {
                            rec.callee_param = ordinal;
                            return;
                        }
                        ++ordinal;
                    }
                });
        }

        auto WalkerCursor::is_unresolved_dependent_operator(
            const CXCursor& call) -> bool
        {
            if (cg::clang::kind(call) != CXCursor_CallExpr)
            {
                return false;
            }
            for (const CXCursor& kid : direct_children(call))
            {
                const CXCursor inner = unwrap_expr(kid);
                CXCursor       ref{};
                if (cg::clang::kind(inner) == CXCursor_OverloadedDeclRef)
                {
                    ref = inner;
                }
                else if (cg::clang::kind(inner) == CXCursor_DeclRefExpr)
                {
                    ref = cg::clang::referenced(inner);
                }
                else
                {
                    continue;
                }
                if (cg::clang::is_null(ref)
                    || cg::clang::kind(ref) != CXCursor_OverloadedDeclRef)
                {
                    continue;
                }
                const std::string name = cg::clang::spelling(ref);
                if (cg::clang::is_operator_spelling(name)
                    && name != "operator()")
                {
                    return true;
                }
            }
            return false;
        }

        auto WalkerCursor::source_location_before(
            const cg::clang::SourceLocation& lhs,
            const cg::clang::SourceLocation& rhs) -> bool
        {
            if (lhs.file.empty() || rhs.file.empty() || lhs.file != rhs.file
                || lhs.line == 0 || rhs.line == 0)
            {
                return false;
            }
            return lhs.line < rhs.line
                   || (lhs.line == rhs.line && lhs.column < rhs.column);
        }

        auto WalkerCursor::is_function_node_kind(CXCursorKind k) -> bool
        {
            return cg::clang::is_callable_decl_kind(k)
                   || k == CXCursor_LambdaExpr;
        }

        auto WalkerCursor::function_child_unevaluated(
            CXCursorKind    fn_kind,
            const CXCursor& child) -> bool
        {
            const CXCursorKind ck = cg::clang::kind(child);
            if (fn_kind == CXCursor_Constructor)
            {
                return ck == CXCursor_ParmDecl
                       || ck == CXCursor_TemplateTypeParameter
                       || ck == CXCursor_NonTypeTemplateParameter
                       || ck == CXCursor_TemplateTemplateParameter
                       || ck == CXCursor_TypeRef || ck == CXCursor_NamespaceRef
                       || ck == CXCursor_TemplateRef;
            }
            if (fn_kind == CXCursor_LambdaExpr)
            {
                return false;
            }
            return ck != CXCursor_CompoundStmt && ck != CXCursor_CXXTryStmt;
        }

        auto WalkerCursor::same_cursor_span(
            const CXCursor& lhs,
            const CXCursor& rhs) -> bool
        {
            if (cg::clang::kind(lhs) != cg::clang::kind(rhs))
            {
                return false;
            }
            const cg::clang::SourceExtent a = cg::clang::extent(lhs);
            const cg::clang::SourceExtent b = cg::clang::extent(rhs);
            return a.begin.file == b.begin.file && a.begin.line == b.begin.line
                   && a.begin.column == b.begin.column
                   && a.end.file == b.end.file && a.end.line == b.end.line
                   && a.end.column == b.end.column && !a.begin.file.empty();
        }

        auto WalkerCursor::call_context_in(
            const CXCursor& node,
            const CXCursor& target,
            bool            uneval) -> bool
        {
            if (cg::clang::equal_cursors(node, target)
                || same_cursor_span(node, target))
            {
                return uneval;
            }
            const CXCursorKind nk = cg::clang::kind(node);
            bool               children_uneval = uneval;
            switch (nk)
            {
            case CXCursor_TypeAliasDecl:
            case CXCursor_TypedefDecl:
            case CXCursor_StaticAssert:
            case CXCursor_RequiresExpr:
                children_uneval = true;
                break;
            case CXCursor_CXXTypeidExpr:
                // typeid 操作数只有多态类类型的左值才求值，整体按不求值
                // 处理（宁漏勿猜）：本引擎把 typeid(...) 报成独立种类，
                // 不落入下方一元运算分支。
                children_uneval = true;
                break;
            case CXCursor_UnaryOperator:
            case CXCursor_UnaryExpr:
            {
                // 不求值运算节点按首词元判（sizeof/alignof/noexcept/
                // alignas 与编译器特征探测词元；typeid 的节点是独立种类，
                // 由上方分支处理，不落入此处）；UnaryExpr 的词元取不到时
                // （宏展开的系统头）按不求值保守处理，UnaryExpr 实测覆盖
                // noexcept 节点（CompoundStmt > ReturnStmt > UnaryExpr >
                // CallExpr）。普通一元运算（取址/解引用/取负等）词元不在
                // 名单内，子树保持求值口径。
                const std::vector<std::string> toks =
                    cg::clang::token_spellings(node);
                if (toks.empty())
                {
                    if (nk == CXCursor_UnaryExpr)
                    {
                        children_uneval = true;
                    }
                    break;
                }
                const std::string& head = toks.front();
                if (head == "sizeof" || head == "alignof" || head == "noexcept"
                    || head == "alignas" || head.starts_with("__has_")
                    || head.starts_with("__is_"))
                {
                    children_uneval = true;
                }
                break;
            }
            case CXCursor_UnexposedExpr:
            {
                // __uuidof 一类编译器特征表达式在本引擎报成透明包装节点
                // （拼写为空，首词元即特征词），其操作数不求值；按首词元
                // 窄判，普通包装（表达式剥层依赖此类节点）不受影响。
                const std::vector<std::string> toks =
                    cg::clang::token_spellings(node);
                if (!toks.empty() && toks.front() == "__uuidof")
                {
                    children_uneval = true;
                }
                break;
            }
            case CXCursor_DeclRefExpr:
            case CXCursor_TemplateRef:
                children_uneval = true;
                break;
            default:
                break;
            }
            const bool function_node = is_function_node_kind(nk);
            const bool decl_node =
                nk == CXCursor_VarDecl || nk == CXCursor_FieldDecl;
            cg::clang::SourceLocation node_loc;
            if (!uneval && (function_node || decl_node))
            {
                node_loc = cg::clang::location(node);
            }
            for (const CXCursor& child : direct_children(node))
            {
                bool child_ctx = children_uneval;
                if (!uneval)
                {
                    if (decl_node)
                    {
                        if (source_location_before(
                                cg::clang::location(child),
                                node_loc))
                        {
                            child_ctx = true;
                        }
                    }
                    else if (function_node)
                    {
                        if (function_child_unevaluated(nk, child))
                        {
                            child_ctx = true;
                        }
                    }
                }
                if (call_context_in(child, target, child_ctx))
                {
                    return true;
                }
            }
            return false;
        }

        auto WalkerCursor::is_unevaluated_call(
            const CXCursor& root_fn,
            const CXCursor& call) -> bool
        {
            if (cg::clang::is_null(root_fn) || cg::clang::is_null(call))
            {
                return false;
            }
            return call_context_in(root_fn, call, false);
        }

        auto WalkerCursor::cursor_type_is_dependent(const CXCursor& c) -> bool
        {
            const std::optional<std::string> core =
                cg::clang::canonical_pointee_spelling(c, 0);
            std::string sp =
                core.has_value() ? *core : cg::clang::type_spelling(c);
            if (sp == "<dependent type>")
            {
                return true;
            }
            for (std::string_view qualifier : {"const ", "volatile "})
            {
                while (sp.starts_with(qualifier))
                {
                    sp.erase(0, qualifier.size());
                }
            }
            while (
                !sp.empty()
                && (sp.back() == '*' || sp.back() == '&' || sp.back() == ' '))
            {
                sp.pop_back();
            }
            return sp.find("type-parameter-") != std::string::npos;
        }

        auto WalkerCursor::declaration_is_template_specialization(
            const CXCursor& c) -> bool
        {
            const CXCursor decl = cg::clang::type_declaration(c);
            if (!cg::clang::is_null(decl) && !is_invalid_cursor(decl))
            {
                const CXCursorKind normalized =
                    cg::clang::kind(normalize_record_decl(decl));
                if (normalized == CXCursor_ClassTemplate
                    || normalized
                           == CXCursor_ClassTemplatePartialSpecialization)
                {
                    return true;
                }
            }
            const std::string canonical = cg::clang::canonical_type_spelling(c);
            return canonical.find('<') != std::string::npos
                   && canonical.find('>') != std::string::npos;
        }

        auto WalkerCursor::method_class_is_template_specialization(
            const CXCursor& method) -> bool
        {
            const CXCursor cls =
                cg::clang::semantic_parent(pattern_function_of(method));
            if (cg::clang::is_null(cls) || is_invalid_cursor(cls)
                || !cg::clang::is_record_kind(cg::clang::kind(cls)))
            {
                return false;
            }
            const CXCursorKind normalized =
                cg::clang::kind(normalize_record_decl(cls));
            return normalized == CXCursor_ClassTemplate
                   || normalized == CXCursor_ClassTemplatePartialSpecialization;
        }

        auto WalkerCursor::operator_call_on_concrete_object(
            const CXCursor& call,
            const CXCursor& callee) -> bool
        {
            CXCursor       method{};
            const CXCursor raw = cg::clang::referenced(call);
            if (!cg::clang::is_null(raw)
                && cg::clang::kind(raw) == CXCursor_CXXMethod
                && cg::clang::spelling(raw) == "operator()")
            {
                method = raw;
            }
            if (cg::clang::is_null(method))
            {
                for (const CXCursor& kid : direct_children(call))
                {
                    const CXCursor     inner = unwrap_expr(kid);
                    const CXCursorKind ik = cg::clang::kind(inner);
                    if (ik != CXCursor_DeclRefExpr
                        && ik != CXCursor_MemberRefExpr)
                    {
                        continue;
                    }
                    const CXCursor ref = cg::clang::referenced(inner);
                    if (!cg::clang::is_null(ref)
                        && cg::clang::kind(ref) == CXCursor_CXXMethod
                        && cg::clang::spelling(ref) == "operator()")
                    {
                        method = ref;
                        break;
                    }
                }
            }
            if (cg::clang::is_null(method))
            {
                return false; // 不是已解析的 operator() 成员调用
            }
            return !cursor_type_is_dependent(callee)
                   && !declaration_is_template_specialization(callee)
                   && !method_class_is_template_specialization(method);
        }

    } // namespace collect_detail

} // namespace cg::analysis
