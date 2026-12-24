/**
 * @module cg.analysis.collect.shape
 *
 * @brief 走查器继承链的结构判据层：指针壳与透传 getter 的结构、成员链比对、
 *        运算符调用与接收者依赖形态。类 WalkerShape 继承 WalkerCursor。
 */
export module cg.analysis.collect.shape;

import std;
import cg.util;
import cg.clang.capi.cursor;
import cg.clang.capi.type;
import cg.analysis.collect.common;
import cg.analysis.collect.cursor;

export namespace cg::analysis
{

    namespace collect_detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct WalkerShape : public WalkerCursor
        {
            using WalkerCursor::WalkerCursor;

            /**
             * @brief 转型是否可证明为向下转型（目标记录派生自操作数静态记录）。
             *
             * @internal 只有这种情形才允许把转型目标保留为 Low 候选；上转型/
             * 同类型转型的目标类型绝不能成为动态证据。
             */
            [[nodiscard]]
            auto is_provable_downcast(const CXCursor& cast) -> bool
            {
                const CXCursor operand = cast_operand(cast);
                if (cg::clang::is_null(operand))
                {
                    return false;
                }
                const CXCursor target = cg::clang::type_declaration(cast);
                const CXCursor source =
                    cg::clang::type_declaration(unwrap_expr(operand));
                if (cg::clang::is_null(target) || cg::clang::is_null(source))
                {
                    return false;
                }
                const std::string target_key = record_key_of_decl(target);
                const std::string source_key = record_key_of_decl(source);
                if (target_key.empty() || source_key.empty()
                    || target_key == source_key)
                {
                    return false;
                }
                return derives_from(target, source, 0);
            }

            // ============ 出参包装类/取址方法结构判据（零项目名参与）
            // ============
            // 以下判据函数按派发可行性实现：出参包装类
            // 四判据、取址方法判据四条件 + 成员链比对。判据只依赖
            // canonical 类型的 type-parameter- 标记（依据：C++ 标识符
            // 不含 '-'，不可伪造，零误报）。消费方已接线：
            // is_outparam_wrapper_class 驱动出参壳绑定
            // （bind_outparam_shell / outparam_writeback_call），
            // is_addressof_method 驱动取址槽实参（fill_arg_records）。

            /**
             * @brief 写回证明：`*<field> = <值>` 形态的赋值在方法体内存在。
             *
             * @internal 赋值按 AST opcode 判定（CX_BO_Assign；'=='/'+=' 是
             * 别的 opcode）；LHS 必须是解引用（UnaryOperator '*'），解引用
             * 目标优先按 FieldDecl USR 比对，引用解析失败时按字段名（规
             * 格口径）。索引槽 `slot[i] = v`（LHS 是 ArraySubscript）与静
             * 态写回因此被拒——宁漏勿误。
             */
            [[nodiscard]]
            static auto writes_through_deref(
                const CXCursor& method,
                const CXCursor& field_decl) -> bool;

            /**
             * @brief 透传包装判据（槽位基建，透传 getter 形态）：类模板
             *        C`<T...>` 存在零参成员函数且返回类型直接引用 own 模板形参
             *        （T / T* / T& / T**，canonical 含 type-parameter-0-）→
             *        该类是透传包装，该方法是透传 getter。
             *
             * @internal 与 is_outparam_wrapper_class 同判据族（零项目名参与，
             *           canonical type-parameter- 标记不可伪造）。覆盖
             *           atomic`<T>`::load / optional`<T>`::value /
             * shared_ptr`<T>`::get / `Wrapper`<T>`
             * 及任意自定义包装。嵌套别名形态（inner`<T>`:: type
             * 的间接透传）明确不收——漏收方向。消费侧（类型集 解包把 arg record
             * 并入 receiver 槽）由透传闸挂接。
             *
             * @return 命中时给出 getter 的 own 形参下标；未命中为空。
             */
            [[nodiscard]]
            static auto is_passthrough_getter(
                const CXCursor& method,
                int             own_count,
                int             max_layers = 2) -> int;

            /**
             * @brief 游标的类型剥掉 layers 层指针或引用后是不是 own 模板形参。
             *
             * @internal 判据与 own_tp_index 相同；是则给出形参下标，否则 -1
             *           （剥不出类型串时也是 -1）。
             */
            [[nodiscard]]
            static auto tp_index_of_pointee(
                const CXCursor& cur,
                int             layers,
                int             own_count) -> int
            {
                if (const auto core =
                        cg::clang::canonical_pointee_spelling(cur, layers))
                {
                    return own_tp_index(*core, own_count);
                }
                return -1;
            }

            /**
             * @brief 抽取方法 return 表达式的成员访问链（成员链比对的一侧）。
             *
             * @internal 将 `&F`、`F` 和 `*F` 归一为 `F`，至多去掉一层取址或
             * 解引用前缀。MemberRefExpr
             * 逐段下推基表达式，段身份 = referenced 的 FieldDecl
             * USR（InvalidFile
             * 等垃圾游标记未解析段，不终止下推——同声明异实例要靠更深的段区
             * 分）；DeclRefExpr 到 VarDecl 记静态成员段（类静态/局部静态）；
             * 基表达式类型是指针（s_->cur_ 的隐式解引用）、数组下标、转发调用、
             * nullptr、多 return、无体都产生未解析段或不完整链。终止：隐式
             * this（无基子）或 CXXThisExpr。
             */
            [[nodiscard]]
            static auto member_chain_of(const CXCursor& method) -> MemberChain;

            /**
             * @brief 完整成员链比对：operator-> 与取址方法各自 return 链。
             *
             * @internal 基表达式在前逐段比较：两段都可解析且不等 -> Reject（可
             * 证明的异槽，如 Cache::spare 的 spare_ 对 cur_、同声明异实例的
             * a_ 对 b_）；任何未解析段（单侧或双侧）-> Uncertain（宁可降级不冒
             * 充 tie——两侧同 InvalidFile 绝不判 tie）；两链同长、每段全等且都
             * 完整到达隐式 this -> Tie。一侧结束另一侧还有段：较短侧完整且剩
             * 余段可解析 = 深度不等 -> Reject，否则 Uncertain。
             */
            [[nodiscard]]
            static auto compare_member_chains(
                const CXCursor& lhs_method,
                const CXCursor& rhs_method) -> AddressofChain;

            /**
             * @brief 方法/构造所属的类模板 pattern；非类模板语境为空。
             *
             * @internal 特化成员先经 specialized 归一（pattern 成员对
             * specialized 回答 InvalidFile 垃圾，is_addressof_method
             * 同款导航）；语义父类再
             * 归一到主模板。非模板类返回空（单一判据的语料只覆盖类模板）。
             */
            [[nodiscard]]
            static auto pattern_class_of(const CXCursor& fn) -> CXCursor
            {
                CXCursor cls =
                    cg::clang::semantic_parent(pattern_function_of(fn));
                if (cg::clang::is_null(cls) || is_invalid_cursor(cls)
                    || !cg::clang::is_record_kind(cg::clang::kind(cls)))
                {
                    return CXCursor{};
                }
                const CXCursor primary = cg::clang::specialized_template(cls);
                if (!cg::clang::is_null(primary) && !is_invalid_cursor(primary)
                    && cg::clang::kind(primary) == CXCursor_ClassTemplate)
                {
                    cls = primary;
                }
                return cg::clang::kind(cls) == CXCursor_ClassTemplate
                           ? cls
                           : CXCursor{};
            }

            /**
             * @brief 指针式类判据（容器元素槽的单一判据 +
             * 存储面守卫，零名字参与）。
             *
             * 定义：类模板 pattern 直属
             * operator->（CXXMethod/FunctionTemplate） 的结果 canonical
             * 剥一层拼写含 "type-parameter-"（记指针式），且 存在直属字段
             * canonical 剥一层恰为 own 模板形参下标（T* 存储面）。 soundness
             * 边界：libc++ 三智能指针满足；容器无 operator-> 不满足；
             * 出参包装（T** 字段剥一层是 "type-parameter-0-0 *"，own 下标拒）
             * 不满足。fallback（漏收方向）：operator-> 在基类、存储经嵌套壳
             * （TwoSlot 形态）、非模板包装类。
             */
            [[nodiscard]]
            static auto is_pointer_shell_class(const CXCursor& cls) -> bool;

            /**
             * @brief 记录派生判定（derived == base 或沿基类链可达 base，
             *        有界 BFS）。
             *
             * @internal 两侧先经 normalize_record_decl 归一（模板特化基比
             *           对主模板）。深度/宽度封顶（缺候选方向的保守近似），
             *           不可解析基（依赖糖）跳过。出参写回值配对的证明闸
             *           专用——零名字参与。
             */
            [[nodiscard]]
            static auto record_derives_from(
                const CXCursor& derived,
                const CXCursor& base) -> bool;

            /**
             * @brief 恰一个"T* 形参"（canonical 剥一层恰为 own 模板形参下标）的
             *        形参序号；无或多个为 -1。
             *
             * @internal 在 pattern 函数上判定（特化成员的形参 canonical 已是具
             * 体类型，type-parameter- 标记只在 pattern 语境可见——与取址判据的
             * 方法非模板条件同源）；
             * 序号与调用点实参按位对齐（构造与成员调用的 ParmDecl
             * 序即实参序）。
             */
            [[nodiscard]]
            static auto single_tp_pointer_param(
                const CXCursor& fn,
                const CXCursor& cls) -> int;

            /**
             * @brief callee 第 ordinal 形参是否为 record 引用/指针（deref 穿透
             *        的值切片闸）。
             *
             * @internal deref 实参传值形参时对象切片、动态类型恒为声明类型，
             * 把操作数槽的派生集灌进值形参槽即伪造证据——形参类型必须是指向
             * record 的引用/指针才放行。callee 经 referenced_callable 归一（构
             * 造放行、运算符/析构拒绝）；间接调用与模板 pattern 的 dependent 形
             * 参拿不到 record pointee，一律不放行（宁漏勿猜）。
             */
            [[nodiscard]]
            static auto callee_param_takes_record_ref_or_ptr(
                const CXCursor& call,
                const int       ordinal) -> bool;

            /**
             * @brief 壳转型/构造剥壳判定：表达式声明类型（剥糖）的记录是
             *        "指针式壳"——其 pattern 类有 operator-> 且 canonical 结果
             *        剥一层含 type-parameter-（与 container_elem_key 的元素
             *        剥壳同一判据，零名字参与）。
             */
            [[nodiscard]]
            bool casts_to_pointer_shell(const CXCursor& expr);

            /** @brief 把 parent 的直接子里的类型引用子收进 type_refs。 */
            static void collect_type_refs(
                const CXCursor&        parent,
                std::vector<CXCursor>& type_refs)
            {
                for (const CXCursor& kid : direct_children(parent))
                {
                    if (cg::clang::kind(kid) == CXCursor_TypeRef)
                    {
                        type_refs.push_back(kid);
                    }
                }
            }

            /**
             * @brief iid 令牌调用的第 0 模板实参记录；非令牌形态为空游标。
             *
             * @internal 令牌半闸（零名字）：实参是恰零值实参的模板（函数
             *           模板或其实例）调用、恰一个显式类型模板实参且解到
             *           记录。调用游标的结果类型不带模板实参面，显式实参
             *           的唯一结构载体是被调表达式子树里的 TypeRef 子（调
             *           用层与被调表达式层合计恰一）；值实计数只看调用层
             *           （恰被调表达式一个）。接口性/形参位/同接口配对由
             *           各消费闸补齐。
             */
            [[nodiscard]]
            static auto iid_token_template_record(const CXCursor& arg)
                -> CXCursor;

            /**
             * @brief 成员调用的接收者类型是否为裸模板形参（dependent）。
             *
             * @internal 定义：被调用表达式为 MemberRefExpr，且其基表达式的
             * canonical 类型剥掉 cv 限定与指针/引用修饰后整串就是
             * "type-parameter-`<d>`-`<i>`"（裸形参：T / T* / const
             * T&），或拼写为
             * "<dependent type>"（canonical 无从展开的依赖表达式）。
             * soundness 边界：裸形参接收者的成员集未知，成员名查找不可信——
             * libclang 对这类 dependent 成员形态的 referenced 可能幻觉解析到
             * TU 内任意同名成员（实测案例：某模板成员函数
             * body 的 t.error_code 被连到 sol2 的 dump_error::error_code，
             * 污染 down 方向影响面）。成型类模板（W`<T>`&、std::vector`<T>`&、
             * this 的 W`<T>`*）成员集已知、解析可靠，不在拦截面（判据必须是
             * 裸形参，contains 型判定会误杀模板类的 this-> 与类对象调用）。
             * 判据只看基表达式类型、不看 referenced，引擎间行为一致。
             * fallback 清单（漏收方向）：模板体内裸形参接收者的真实调用不建
             * 边——真实边由各实例化点的调用（接收者类型具体）承载；限定名
             * 依赖调用（UnresolvedLookupExpr 形态）不在本守卫内，维持既有
             * indirect 降级。
             */
            [[nodiscard]]
            static auto receiver_type_is_dependent(const CXCursor& call)
                -> bool;

            /**
             * @brief 本游标是否是真正的运算符调用（`v[0]` / `fn(1)`）。
             *
             * @internal libclang 不暴露独立的 CXXOperatorCallExpr kind，它与
             * 函数指针调用同为 CXCursor_CallExpr。真正运算符调用的直接子游标
             * 里含有指向同一 operator 成员的 DeclRefExpr（对象表达式之后）；
             * 而被调用表达式是内层调用时（`a[0]()`），直接子游标是那个内层
             * CallExpr——不能仅凭传播到外层的 operator 名字判定外层是运算符
             * 调用。
             */
            [[nodiscard]]
            static auto is_operator_invocation(
                const CXCursor& call,
                const CXCursor& ref) -> bool;

            /**
             * @brief 透明转发判据的函数体部分（transparent_forwarder_param 的
             *        实现）。
             *
             * @internal def 是函数定义游标（返回类型证据从它取）；def_kids 是
             * 其直接子（形参序从中数）；body 是其 CompoundStmt。逐层判据：
             * 恰一 return（其它语句仅放行 StaticAssert 与纯类型别名
             * DeclStmt）→ 恰一 return 表达式 → static/const cast → 返回类型
             * 是引用 → 操作数剥后是本函数形参的 DeclRef。
             */
            [[nodiscard]]
            static auto forwarder_body_param(
                const CXCursor&              def,
                const std::vector<CXCursor>& def_kids,
                const CXCursor&              body) -> std::optional<int>;
        };

        auto WalkerShape::writes_through_deref(
            const CXCursor& method,
            const CXCursor& field_decl) -> bool
        {
            const std::string field_usr = cg::clang::usr(field_decl);
            const std::string field_name = cg::clang::spelling(field_decl);
            // 有界 DFS：方法体内全部赋值
            // BinaryOperator（节点上限防病态体）。
            std::vector<CXCursor> stack = direct_children(method);
            for (int budget = 4096; budget > 0 && !stack.empty(); --budget)
            {
                const CXCursor c = stack.back();
                stack.pop_back();
                if (cg::clang::kind(c) == CXCursor_BinaryOperator)
                {
                    if (cg::clang::binary_opcode(c) == CX_BO_Assign)
                    {
                        const std::vector<CXCursor> kids = direct_children(c);
                        if (kids.empty())
                        {
                            continue;
                        }
                        const CXCursor lhs = unwrap_expr(kids.front());
                        const std::vector<std::string> lhs_tokens =
                            cg::clang::token_spellings(lhs);
                        const std::vector<CXCursor> lhs_kids =
                            direct_children(lhs);
                        if (cg::clang::kind(lhs) == CXCursor_UnaryOperator
                            && !lhs_tokens.empty() && lhs_tokens.front() == "*"
                            && !lhs_kids.empty())
                        {
                            const CXCursor target =
                                unwrap_expr(lhs_kids.front());
                            const CXCursor ref = cg::clang::referenced(target);
                            if (cg::clang::kind(ref) == CXCursor_FieldDecl)
                            {
                                if (cg::clang::usr(ref) == field_usr)
                                {
                                    return true;
                                }
                            }
                            else if (cg::clang::spelling(target) == field_name)
                            {
                                return true;
                            }
                        }
                    }
                }
                for_each_child(
                    c,
                    [&](const CXCursor& ch) { stack.push_back(ch); });
            }
            return false;
        }

        auto WalkerShape::is_passthrough_getter(
            const CXCursor& method,
            int             own_count,
            int             max_layers) -> int
        {
            int parm_count = 0;
            for_each_child(
                method,
                [&](const CXCursor& p)
                {
                    if (cg::clang::kind(p) == CXCursor_ParmDecl)
                    {
                        ++parm_count;
                    }
                });
            if (parm_count != 0)
            {
                return -1;
            }
            // 值形态 T：结果类型 canonical 全串即 type-parameter-0-`<i>`。
            if (const auto core =
                    cg::clang::canonical_result_pointee_spelling(method, 0))
            {
                const int i = own_tp_index(*core, own_count);
                if (i >= 0)
                {
                    return i;
                }
            }
            // 指针/引用形态：结果类型剥 1-2 层后前缀匹配。
            for (int layers = 1; layers <= max_layers; ++layers)
            {
                if (const auto core =
                        cg::clang::canonical_result_pointee_spelling(
                            method,
                            layers))
                {
                    const int i = own_tp_index(*core, own_count);
                    if (i >= 0)
                    {
                        return i;
                    }
                }
            }
            return -1;
        }

        auto WalkerShape::member_chain_of(const CXCursor& method) -> MemberChain
        {
            MemberChain out;
            if (!cg::clang::is_definition(method))
            {
                return out; // 无体：链不可解析（降级）
            }
            std::vector<CXCursor> returns;
            std::vector<CXCursor> stack = direct_children(method);
            while (!stack.empty() && returns.size() <= 2)
            {
                const CXCursor c = stack.back();
                stack.pop_back();
                if (cg::clang::kind(c) == CXCursor_ReturnStmt)
                {
                    returns.push_back(c);
                    continue;
                }
                for_each_child(
                    c,
                    [&](const CXCursor& ch) { stack.push_back(ch); });
            }
            if (returns.size() != 1)
            {
                return out; // 无 return / 多 return：无法证明单一链
            }
            const std::vector<CXCursor> ret_kids =
                direct_children(returns.front());
            if (ret_kids.empty())
            {
                return out;
            }
            CXCursor e = unwrap_expr(ret_kids.front());
            if (cg::clang::kind(e) == CXCursor_UnaryOperator)
            {
                const std::vector<std::string> toks =
                    cg::clang::token_spellings(e);
                if (!toks.empty()
                    && (toks.front() == "&" || toks.front() == "*"))
                {
                    const std::vector<CXCursor> uk = direct_children(e);
                    if (!uk.empty())
                    {
                        e = unwrap_expr(uk.front());
                    }
                }
            }
            std::vector<ChainSegment> leaf_first;
            bool                      terminal = false;
            for (int depth = 0; depth < 8 && !terminal; ++depth)
            {
                e = unwrap_expr(e);
                const CXCursorKind k = cg::clang::kind(e);
                if (k == CXCursor_MemberRefExpr)
                {
                    const CXCursor ref = cg::clang::referenced(e);
                    if (cg::clang::kind(ref) == CXCursor_FieldDecl)
                    {
                        leaf_first.push_back({true, true, cg::clang::usr(ref)});
                    }
                    else
                    {
                        leaf_first.push_back({}); // InvalidFile：未解析段
                    }
                    const std::vector<CXCursor> kids = direct_children(e);
                    if (kids.empty())
                    {
                        terminal = true; // 隐式 this 成员访问无基子
                        break;
                    }
                    const CXCursor base = kids.front();
                    if (cg::clang::canonical_type_class(base)
                        == cg::clang::TypeClass::Pointer)
                    {
                        leaf_first.push_back({}); // 经指针基（s_->f）：解析失败
                        break;
                    }
                    e = base;
                    continue;
                }
                if (k == CXCursor_DeclRefExpr)
                {
                    const CXCursor ref = cg::clang::referenced(e);
                    if (cg::clang::kind(ref) == CXCursor_VarDecl)
                    {
                        leaf_first.push_back(
                            {true, false, cg::clang::usr(ref)});
                        terminal = true;
                    }
                    else
                    {
                        leaf_first.push_back({});
                    }
                    break;
                }
                if (k == CXCursor_CXXThisExpr)
                {
                    terminal = true;
                    break;
                }
                leaf_first.push_back({}); // 数组下标/转发调用/nullptr/…
                break;
            }
            std::ranges::reverse(leaf_first);
            out.complete =
                terminal
                && std::ranges::all_of(
                    leaf_first,
                    [](const ChainSegment& s) { return s.resolved; });
            out.segments = std::move(leaf_first);
            return out;
        }

        auto WalkerShape::compare_member_chains(
            const CXCursor& lhs_method,
            const CXCursor& rhs_method) -> AddressofChain
        {
            const MemberChain lhs = member_chain_of(lhs_method);
            const MemberChain rhs = member_chain_of(rhs_method);
            for (std::size_t i = 0;; ++i)
            {
                const bool l_end = i >= lhs.segments.size();
                const bool r_end = i >= rhs.segments.size();
                if (l_end && r_end)
                {
                    return lhs.complete && rhs.complete
                               ? AddressofChain::Tie
                               : AddressofChain::Uncertain;
                }
                if (l_end || r_end)
                {
                    const MemberChain& shorter = l_end ? lhs : rhs;
                    if (!shorter.complete)
                    {
                        return AddressofChain::Uncertain;
                    }
                    const ChainSegment& rest =
                        l_end ? rhs.segments[i] : lhs.segments[i];
                    return rest.resolved ? AddressofChain::Reject
                                         : AddressofChain::Uncertain;
                }
                const ChainSegment& a = lhs.segments[i];
                const ChainSegment& b = rhs.segments[i];
                if (!a.resolved || !b.resolved)
                {
                    return AddressofChain::Uncertain;
                }
                if (a.usr != b.usr || a.is_field != b.is_field)
                {
                    return AddressofChain::Reject;
                }
            }
        }

        auto WalkerShape::is_pointer_shell_class(const CXCursor& cls) -> bool
        {
            if (cg::clang::kind(cls) != CXCursor_ClassTemplate)
            {
                return false;
            }
            int own_count = 0;
            for_each_child(
                cls,
                [&](const CXCursor& ch)
                {
                    if (cg::clang::kind(ch) == CXCursor_TemplateTypeParameter)
                    {
                        ++own_count;
                    }
                });
            if (own_count == 0)
            {
                return false;
            }
            bool arrow = false;
            bool stored = false;
            for_each_child(
                cls,
                [&](const CXCursor& ch)
                {
                    const CXCursorKind k = cg::clang::kind(ch);
                    if (k == CXCursor_FieldDecl)
                    {
                        if (const auto core =
                                cg::clang::canonical_pointee_spelling(ch, 1))
                        {
                            stored =
                                stored || own_tp_index(*core, own_count) >= 0;
                        }
                    }
                    else if (
                        (k == CXCursor_CXXMethod
                         || k == CXCursor_FunctionTemplate)
                        && cg::clang::spelling(ch) == "operator->")
                    {
                        if (const auto pointee =
                                cg::clang::canonical_result_pointee_spelling(
                                    ch,
                                    1);
                            pointee
                            && pointee->find("type-parameter-")
                                   != std::string::npos)
                        {
                            arrow = true;
                        }
                    }
                });
            return arrow && stored;
        }

        auto WalkerShape::record_derives_from(
            const CXCursor& derived,
            const CXCursor& base) -> bool
        {
            const CXCursor        want = normalize_record_decl(base);
            std::vector<CXCursor> frontier{derived};
            cg::util::StringSet   seen{cg::clang::usr(derived)};
            for (int depth = 0;
                 depth < 6 && !frontier.empty() && seen.size() <= 64;
                 ++depth)
            {
                for (const CXCursor& cur : frontier)
                {
                    if (cg::clang::equal_cursors(
                            normalize_record_decl(cur),
                            want))
                    {
                        return true;
                    }
                }
                std::vector<CXCursor> next;
                for (const CXCursor& cur : frontier)
                {
                    for_each_child(
                        cur,
                        [&](const CXCursor& ch)
                        {
                            if (cg::clang::kind(ch)
                                != CXCursor_CXXBaseSpecifier)
                            {
                                return;
                            }
                            const CXCursor base_decl =
                                cg::clang::type_declaration(ch);
                            if (cg::clang::is_null(base_decl)
                                || is_invalid_cursor(base_decl))
                            {
                                return;
                            }
                            if (seen.insert(cg::clang::usr(base_decl)).second)
                            {
                                next.push_back(base_decl);
                            }
                        });
                }
                frontier = std::move(next);
            }
            return false;
        }

        auto WalkerShape::single_tp_pointer_param(
            const CXCursor& fn,
            const CXCursor& cls) -> int
        {
            int own_count = 0;
            for_each_child(
                cls,
                [&](const CXCursor& ch)
                {
                    if (cg::clang::kind(ch) == CXCursor_TemplateTypeParameter)
                    {
                        ++own_count;
                    }
                });
            int  found = -1;
            int  pos = -1;
            bool ambiguous = false;
            for_each_child(
                fn,
                [&](const CXCursor& p)
                {
                    if (cg::clang::kind(p) != CXCursor_ParmDecl)
                    {
                        return;
                    }
                    ++pos;
                    if (const auto core =
                            cg::clang::canonical_pointee_spelling(p, 1);
                        core && own_tp_index(*core, own_count) >= 0)
                    {
                        if (found >= 0)
                        {
                            ambiguous = true; // 多个 T* 形参：无法证明唯一槽
                            return;
                        }
                        found = pos;
                    }
                });
            return ambiguous ? -1 : found;
        }

        auto WalkerShape::callee_param_takes_record_ref_or_ptr(
            const CXCursor& call,
            const int       ordinal) -> bool
        {
            const CXCursor callee = referenced_callable(call);
            if (cg::clang::is_null(callee) || is_invalid_cursor(callee))
            {
                return false;
            }
            int  seen = 0;
            bool verdict = false;
            bool hit = false;
            for_each_child(
                callee,
                [&](const CXCursor& ch)
                {
                    if (hit || cg::clang::kind(ch) != CXCursor_ParmDecl)
                    {
                        return;
                    }
                    if (seen == ordinal)
                    {
                        verdict = cg::clang::is_pointer_or_reference(ch)
                                  && pointee_is_record(ch);
                        hit = true; // 序号到位（找到即停）
                        return;
                    }
                    ++seen;
                });
            return verdict;
        }

        bool WalkerShape::casts_to_pointer_shell(const CXCursor& expr)
        {
            const CXCursor inst = cg::clang::type_declaration(expr);
            if (cg::clang::is_null(inst) || is_invalid_cursor(inst))
            {
                return false;
            }
            const CXCursor pattern = cg::clang::specialized_template(inst);
            if (cg::clang::is_null(pattern) || is_invalid_cursor(pattern)
                || cg::clang::kind(pattern) != CXCursor_ClassTemplate)
            {
                return false;
            }
            bool shell = false;
            for_each_child(
                pattern,
                [&](const CXCursor& ch)
                {
                    if (shell)
                    {
                        return; // 已命中（找到即停）
                    }
                    const CXCursorKind k = cg::clang::kind(ch);
                    if ((k != CXCursor_CXXMethod
                         && k != CXCursor_FunctionTemplate)
                        || cg::clang::spelling(ch) != "operator->")
                    {
                        return;
                    }
                    if (const auto pointee =
                            cg::clang::canonical_result_pointee_spelling(ch, 1);
                        pointee
                        && pointee->find("type-parameter-")
                               != std::string::npos)
                    {
                        shell = true;
                    }
                });
            return shell;
        }

        auto WalkerShape::iid_token_template_record(const CXCursor& arg)
            -> CXCursor
        {
            const CXCursor core = unwrap_expr(strip_casts(arg));
            if (cg::clang::kind(core) != CXCursor_CallExpr)
            {
                return CXCursor{};
            }
            const CXCursor callee = cg::clang::referenced(core);
            if (cg::clang::is_null(callee))
            {
                return CXCursor{};
            }
            const CXCursorKind ck = cg::clang::kind(callee);
            if (ck != CXCursor_FunctionTemplate
                && (ck != CXCursor_FunctionDecl
                    || cg::clang::is_null(
                        cg::clang::specialized_template(callee))))
            {
                return CXCursor{};
            }
            const std::vector<CXCursor> kids = direct_children(core);
            if (kids.empty())
            {
                return CXCursor{};
            }
            std::size_t           non_type = 0;
            std::vector<CXCursor> type_refs;
            for (const CXCursor& kid : kids)
            {
                if (cg::clang::kind(kid) == CXCursor_TypeRef)
                {
                    type_refs.push_back(kid);
                    continue;
                }
                if (!is_type_ref(kid))
                {
                    ++non_type;
                }
            }
            collect_type_refs(unwrap_expr(kids.front()), type_refs);
            if (non_type != 1 || type_refs.size() != 1)
            {
                return CXCursor{}; // 恰被调表达式（零值实参）+ 单类型实参
            }
            const CXCursor rec = cg::clang::referenced(type_refs.front());
            if (cg::clang::is_null(rec) || is_invalid_cursor(rec)
                || !cg::clang::is_record_kind(cg::clang::kind(rec)))
            {
                return CXCursor{};
            }
            return rec;
        }

        auto WalkerShape::receiver_type_is_dependent(const CXCursor& call)
            -> bool
        {
            const std::vector<CXCursor> kids = direct_children(call);
            if (kids.empty())
            {
                return false;
            }
            const CXCursor callee = unwrap_expr(kids.front());
            if (cg::clang::kind(callee) != CXCursor_MemberRefExpr)
            {
                return false;
            }
            const std::vector<CXCursor> member_kids = direct_children(callee);
            if (member_kids.empty())
            {
                return false; // 隐式 this：本类 pattern 方法可正常解析
            }
            const CXCursor base = member_kids.front();
            if (const auto core =
                    cg::clang::canonical_pointee_spelling(base, 0))
            {
                std::string_view sp = *core;
                if (sp == "<dependent type>")
                {
                    return true; // canonical 无从展开的依赖表达式
                }
                for (std::string_view qualifier : {"const ", "volatile "})
                {
                    while (sp.starts_with(qualifier))
                    {
                        sp.remove_prefix(qualifier.size());
                    }
                }
                while (!sp.empty()
                       && (sp.back() == '*' || sp.back() == '&'
                           || sp.back() == ' '))
                {
                    sp.remove_suffix(1);
                }
                return sp.starts_with("type-parameter-");
            }
            return cg::clang::type_spelling(base) == "<dependent type>";
        }

        auto WalkerShape::is_operator_invocation(
            const CXCursor& call,
            const CXCursor& ref) -> bool
        {
            if (cg::clang::is_null(ref)
                || cg::clang::kind(ref) != CXCursor_CXXMethod)
            {
                return false;
            }
            const std::string name = cg::clang::spelling(ref);
            if (!name.starts_with("operator"))
            {
                return false;
            }
            // operator() 是函数对象调用（std::function/lambda/仿函数
            // 的调用形态），恰是用户间接调用——不属"运算符不是间接调用"
            // 的拦截面，放行给 indirect 路径（槽锚点提取在
            // indirect_call）。
            if (name == "operator()")
            {
                return false;
            }
            bool hit = false;
            for_each_child(
                call,
                [&](const CXCursor& kid)
                {
                    if (hit)
                    {
                        return; // 已命中（找到即停）
                    }
                    const CXCursor inner = unwrap_expr(kid);
                    if (cg::clang::kind(inner) != CXCursor_DeclRefExpr)
                    {
                        return;
                    }
                    const CXCursor operator_ref = cg::clang::referenced(inner);
                    if (!cg::clang::is_null(operator_ref)
                        && cg::clang::kind(operator_ref) == CXCursor_CXXMethod
                        && cg::clang::spelling(operator_ref) == name)
                    {
                        hit = true;
                    }
                });
            return hit;
        }

        auto WalkerShape::forwarder_body_param(
            const CXCursor&              def,
            const std::vector<CXCursor>& def_kids,
            const CXCursor&              body) -> std::optional<int>
        {
            const std::vector<CXCursor> body_kids = direct_children(body);
            const CXCursor*             ret = nullptr;
            for (const CXCursor& ch : body_kids)
            {
                const CXCursorKind ck = cg::clang::kind(ch);
                if (ck == CXCursor_ReturnStmt)
                {
                    if (ret != nullptr)
                    {
                        return std::nullopt; // 多条 return：不判
                    }
                    ret = &ch;
                    continue;
                }
                if (ck == CXCursor_StaticAssert)
                {
                    continue; // 声明级子，无运行期效果
                }
                if (ck == CXCursor_DeclStmt)
                {
                    // 纯类型别名声明（using/typedef）放行——标准库 move 的
                    // `using U = remove_reference_t`<T>`;` 书写形态；含变量
                    // 声明（初始化有副作用）拒收。
                    const std::vector<CXCursor> decl_kids = direct_children(ch);
                    bool                        alias_only = !decl_kids.empty();
                    for (const CXCursor& dk : decl_kids)
                    {
                        const CXCursorKind dkk = cg::clang::kind(dk);
                        if (dkk != CXCursor_TypeAliasDecl
                            && dkk != CXCursor_TypedefDecl)
                        {
                            alias_only = false;
                            break;
                        }
                    }
                    if (alias_only)
                    {
                        continue;
                    }
                }
                return std::nullopt; // 还有别的语句：不判
            }
            if (ret == nullptr)
            {
                return std::nullopt;
            }
            const std::vector<CXCursor> ret_kids = direct_children(*ret);
            const CXCursor*             value = nullptr;
            for (const CXCursor& ch : ret_kids)
            {
                if (is_type_ref(ch))
                {
                    continue;
                }
                if (value != nullptr)
                {
                    return std::nullopt; // 多表达式：不判
                }
                value = &ch;
            }
            if (value == nullptr)
            {
                return std::nullopt;
            }
            const CXCursorKind vk = cg::clang::kind(*value);
            if (vk != CXCursor_CXXStaticCastExpr
                && vk != CXCursor_CXXConstCastExpr)
            {
                return std::nullopt;
            }
            // 引用证据取函数返回类型的 raw kind（依赖名引用的 canonical
            // 与 cast 表达式类型都会折叠，唯一稳定证据是 raw 返回类型）。
            const cg::clang::TypeClass rc = cg::clang::result_type_class(def);
            if (rc != cg::clang::TypeClass::LValueReference
                && rc != cg::clang::TypeClass::RValueReference)
            {
                return std::nullopt; // 按值返回：转发出去的是拷贝
            }
            const std::vector<CXCursor> cast_kids = direct_children(*value);
            const CXCursor*             operand = nullptr;
            for (const CXCursor& ch : cast_kids)
            {
                if (is_type_ref(ch))
                {
                    continue;
                }
                if (operand != nullptr)
                {
                    return std::nullopt; // 多操作数：不判
                }
                operand = &ch;
            }
            if (operand == nullptr)
            {
                return std::nullopt;
            }
            const CXCursor inner = unwrap_expr(*operand);
            if (cg::clang::kind(inner) != CXCursor_DeclRefExpr)
            {
                return std::nullopt;
            }
            const CXCursor parm = cg::clang::referenced(inner);
            if (cg::clang::kind(parm) != CXCursor_ParmDecl)
            {
                return std::nullopt; // 返回字段/全局：不是转发器
            }
            int ordinal = 0;
            for (const CXCursor& ch : def_kids)
            {
                if (cg::clang::kind(ch) == CXCursor_ParmDecl)
                {
                    if (cg::clang::equal_cursors(ch, parm))
                    {
                        return ordinal;
                    }
                    ++ordinal;
                }
            }
            return std::nullopt; // 形参不来自本函数定义：不判
        }

    } // namespace collect_detail

} // namespace cg::analysis
