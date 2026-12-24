/**
 * @module cg.analysis.collect.hint
 *
 * @brief 走查器继承链的线索层：表达式线索推导、iid 锁形态调用、壳存储与
 *        出参写回的消费。类 WalkerHint 继承 WalkerReceiver。
 */
export module cg.analysis.collect.hint;

import std;
import cg.util;
import cg.clang.capi.model;
import cg.clang.capi.cursor;
import cg.clang.capi.type;
import cg.analysis.model;
import cg.analysis.collect.common;
import cg.analysis.collect.receiver;

export namespace cg::analysis
{

    namespace collect_detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct WalkerHint : public WalkerReceiver
        {
            using WalkerReceiver::WalkerReceiver;

            /**
             * @brief LHS 解引用 = 出参写回（*pp = e / *obj.pp_field = e）。
             *
             * @internal 目标槽取解引用下的变量/字段（数组下标/再解引用不是槽，
             * 宁漏勿误）；RHS 是 static_cast<I*>(this) 的 QI 形态发 [所在类]
             * 单键 Low 证据（动态类型 ∈ {所在类及其派生} 的 under-近似；派生
             * 闭包由 propagate 按 extends 边展开成 over-近似）。
             * @return LHS 是否为赋值语义的 "*" 解引用形态——形态命中即终结本
             *         语句处理；非赋值语义的解引用 LHS（*p += … 之类）返回
             *         false，落回下文并因 LHS 非 DeclRefExpr/MemberRefExpr 自
             *         然不产线索。
             */
            bool consume_outparam_writeback(
                const CXCursor&              c,
                const std::vector<CXCursor>& kids,
                const CXCursor&              rhs,
                std::vector<std::string>     keys,
                const std::string&           related_var,
                const std::string&           related_key,
                const Ctx&                   ctx);

            /**
             * @brief 变量声明初始化即函数目标的取址证据发射。
             *
             * @param owner_key       线索归属键（函数键或全局变量键）。
             * @param var             变量名。
             * @param loc             声明位置。
             * @param target          function_target_key 取到的函数目标键。
             * @param confidence      置信度。
             * @param fallback_reason 原因标签。
             *
             * @internal 局部声明初始化与全局函数指针声明初始化共用同一形状：
             *           目标键入 type_keys，来源复用 AddressOfObject；发射
             *           入口只有这一个。
             */
            void emit_function_seed(
                const std::string&               owner_key,
                const std::string&               var,
                const cg::clang::SourceLocation& loc,
                const std::string&               target,
                Confidence                       confidence,
                std::string_view                 fallback_reason);

            /**
             * @brief 从初始化/返回表达式推导线索；返回是否产出了动态线索。
             */
            void hint_from_expr(
                const CXCursor&    expr,
                const std::string& owner,
                const std::string& var,
                const std::string& file,
                int                line,
                int                col,
                const std::string& fn_key = {});

            /**
             * @brief 调用表达式的线索推导（hint_from_expr 的调用表达式分支）。
             *
             * 运算符调用不发；iid 锁定形态整档终结；静态工厂穿透与构造穿透
             * 递归到指针位实参；出参包装构造只登记绑定；具名被调者按
             * make_unique/make_shared、透传 getter、跨翻译单元调用、按值返回
             * 记录四档处理。
             *
             * @internal hint 是调用方预填了所有者、变量、位置与静态类型的线索
             *           记录，这里只补动态证据字段并经 with_source 或直接发射。
             */
            template <typename Emit>
            void hint_from_call(
                const CXCursor&    expr,
                const std::string& owner,
                const std::string& var,
                const std::string& file,
                int                line,
                int                col,
                const std::string& fn_key,
                TypeHintRec&       hint,
                Emit&&             with_source)
            {
                // 运算符调用绝不提供对象创建证据：range-for 绑定与智能指针
                // 接收者是 `operator*`/`operator->`
                // 调用，其静态元素类型不是 动态类型。
                if (is_operator_call(expr))
                {
                    return;
                }
                // iid 锁形态的成员模板调用（recv.As<IFace>(IidOf<IFace>())
                // 家族）：单显式类型模板实参是接口记录、存在同接口的 iid
                // 令牌实参（QI 契约锚点）、结果类型是该接口一级指针——
                // 结果槽落接口级类型（实现族闭包由 propagate 展开，实现
                // 族多于一时决议端停 may）。判据纯结构（零名字），命中整
                // 档终结（下方返回边/记录兜底都不适用）。
                if (const CXCursor iface = iid_locked_call_result(expr);
                    !cg::clang::is_null(iface))
                {
                    // As 形态同款熔断（见 iid_lock_call 的熔断注释）：
                    // 判据命中整档终结，证据行不发射。
                    return;
                }
                // 断链 5（值槽/返回槽）：静态方法壳工厂穿透——`类::方法(T*)`
                // 返回壳的工厂形态与构造穿透方向互补（构造是
                // `壳(实参)`、工厂是 `类::方法(实参)`），T* 位实参才是
                // pointee 证据，命中即递归保级；壳上静态方法而判据细节不过
                // （多 T* 位/无 T* 位/返回非 own 壳）时整档不发：值槽落点是
                // 壳槽（pointee 语义），下方"按值返回记录"兜底与函数体返回
                // 值追源都会把壳类型灌进壳槽（与构造版壳阻断同款，宁漏勿
                // 猜）。
                if (const CXCursor factory_ref = cg::clang::referenced(expr);
                    !cg::clang::is_null(factory_ref)
                    && cg::clang::kind(factory_ref) == CXCursor_CXXMethod
                    && cg::clang::is_static_method(factory_ref))
                {
                    const CXCursor source =
                        shell_factory_pointee_argument(expr, factory_ref);
                    if (!cg::clang::is_null(source))
                    {
                        hint_from_expr(
                            source,
                            owner,
                            var,
                            file,
                            line,
                            col,
                            fn_key);
                        return;
                    }
                    if (is_shell_static_factory_shape(factory_ref))
                    {
                        return;
                    }
                }
                // 构造折叠（Constructor 引用的 CallExpr）三档：
                // 出参包装壳（结构判据命中）构造只登记函数内绑定表
                //       （pp 槽），不把壳当证据，维持既有 DirectAggregate
                //       兜底（Set 写回在 call_site 侧接线）；
                // 指针式壳（operator-> 剥一层 canonical 含
                //       type-parameter- 的单一判据 + 直属 T* 字段存储面）的
                //       构造穿透——恰一个 T* 形参位的实参才是 pointee 证据，
                //       递归保级（new 保持 DirectNew High
                //       等实参证据置信）；
                // 既有名义档：unique_ptr/shared_ptr 拼写（libc++ 成员模板
                //       构造深度 1，不满足穿透判据的 own
                //       下标判据，靠名字兜底）。
                if (const CXCursor any_ref = cg::clang::referenced(expr);
                    !cg::clang::is_null(any_ref)
                    && cg::clang::kind(any_ref) == CXCursor_Constructor)
                {
                    if (bind_outparam_shell(expr, any_ref, owner, var))
                    {
                        // 绑定已登记，落 DirectAggregate 兜底。
                    }
                    else if (is_smart_pointer_construction(expr))
                    {
                        const CXCursor operand = cast_operand(expr);
                        if (!cg::clang::is_null(operand))
                        {
                            hint_from_expr(
                                operand,
                                owner,
                                var,
                                file,
                                line,
                                col,
                                fn_key);
                        }
                        return;
                    }
                    else
                    {
                        const CXCursor source =
                            shell_pointee_argument(expr, any_ref);
                        if (!cg::clang::is_null(source))
                        {
                            hint_from_expr(
                                source,
                                owner,
                                var,
                                file,
                                line,
                                col,
                                fn_key);
                            return;
                        }
                        // 壳构造无 T* 形参位（默认/拷贝/move 构造）：落点槽
                        // 的消费语义是 pointee（与构造穿透同款
                        // 惯例），壳自身的静态类型 绝不能当 pointee
                        // 动态证据——整档 no-op（宁漏勿
                        // 猜），阻断下方"按值返回记录"的 DirectAggregate 兜
                        // 底把壳类型灌进壳槽。拷贝/move 构造的单源操作数
                        // 发 pointee 别名行到源壳变量槽（返回槽壳透传，
                        // 断链在中继第一跳的补边）。
                        const CXCursor shell_cls = pattern_class_of(any_ref);
                        if (!cg::clang::is_null(shell_cls)
                            && is_pointer_shell_cached(shell_cls))
                        {
                            shell_copy_source_alias(expr, any_ref, owner, var);
                            return;
                        }
                    }
                    if (is_callable_type(expr))
                    {
                        if (const CXCursor bound =
                                constructor_binding_operand(expr, any_ref);
                            !cg::clang::is_null(bound)
                            && !cg::clang::equal_cursors(bound, expr))
                        {
                            hint_from_expr(
                                bound,
                                owner,
                                var,
                                file,
                                line,
                                col,
                                fn_key);
                            return;
                        }
                    }
                }
                const CXCursor ref = referenced_callable(expr);
                if (!cg::clang::is_null(ref)
                    && cg::clang::kind(ref) != CXCursor_Constructor)
                {
                    const std::string callee = cg::clang::spelling(ref);
                    if (callee == "make_unique" || callee == "make_shared")
                    {
                        const CXCursor arg0 =
                            cg::clang::type_template_arg_declaration(expr, 0);
                        const std::string key = record_key_of_decl(arg0);
                        if (!key.empty())
                        {
                            hint.type_keys.push_back(key);
                            with_source(
                                callee == "make_unique"
                                    ? HintSource::MakeUnique
                                    : HintSource::MakeShared,
                                Confidence::Medium);
                            return;
                        }
                    }
                    // 断链 1（值槽）：透传 getter 调用的值槽（auto r =
                    // p.Get() / return p.Get()）——返回值即壳实例槽的
                    // pointee，别名 到接收者槽（函数内传播拷贝），不把
                    // getter 模式的 #ret（pattern
                    // 字段别名，恒空）当传播边。
                    if (cg::clang::kind(ref) == CXCursor_CXXMethod)
                    {
                        const CXCursor obj = passthrough_getter_object(expr);
                        if (!cg::clang::is_null(obj))
                        {
                            const ReceiverInfo ri = describe_receiver(obj);
                            if (!ri.name.empty() && ri.name != "this")
                            {
                                hint.related_var = ri.owner_key.empty()
                                                       ? ri.name
                                                       : encode_field_slot(
                                                             ri.owner_key,
                                                             ri.name);
                                hint.related_key = {};
                                hint.source = HintSource::ReturnFlow;
                                hint.confidence = Confidence::Medium;
                                hint.fallback_reason = "getter_pointee";
                                emit_hint(hint);
                                return;
                            }
                            return; // 接收者不可寻址（隐式 this）：不发
                        }
                    }
                    // 跨 TU 的声明/定义：本 TU 只看得见声明，定义在另一个
                    // TU 里，因此 related_key 存延迟解析描述符（由
                    // propagate 在整库符号表上解析），而不是内嵌文件位置的
                    // unique_key。
                    const std::string callee_file =
                        norm(cg::clang::location(ref));
                    if (under_roots(callee_file, opt))
                    {
                        hint.related_key =
                            encode_method_ref(method_ref_of(ref));
                        hint.source = HintSource::ReturnFlow;
                        hint.confidence = Confidence::Medium;
                        hint.fallback_reason =
                            std::string{source_name(HintSource::ReturnFlow)};
                        emit_hint(hint);
                        return;
                    }
                }
                // 构造函数调用（C API 无 CXXConstructExpr 种类）或记录按值
                // 返回：静态类型就是动态类型。
                hint.type_keys = expr_type_keys(expr);
                if (!hint.type_keys.empty()
                    && !cg::clang::is_pointer_or_reference(expr))
                {
                    with_source(HintSource::DirectAggregate, Confidence::High);
                    return;
                }
                return;
            }

            void return_stmt(const CXCursor& c, const Ctx& ctx)
            {
                if (ctx.fn_key.empty())
                {
                    return;
                }
                const std::vector<CXCursor> kids = direct_children(c);
                if (kids.empty())
                {
                    return;
                }
                const cg::clang::SourceLocation loc = cg::clang::location(c);
                hint_from_expr(
                    kids.front(),
                    ctx.fn_key,
                    std::string{return_slot},
                    norm(loc),
                    static_cast<int>(loc.line),
                    static_cast<int>(loc.column),
                    ctx.fn_key);
            }

            /**
             * @brief 断链 2a：ctor
             * 初始化列表的成员字段写侧穿透（壳/普通分流）。
             *
             * @internal Holder(IFace* p) : f_{p} / f_{std::move(s)}——字段静态类
             * 型命中指针式壳（typed_pointer_shell，与构造穿透同一判据）时，RHS
             * 的 pointee 证据落 FieldFlow 行（槽类型集语义 =
             * pointee）；字段非壳走
             * 普通字段臂（ctor_plain_field_init，槽类型集语义 =
             * 值本身）。libclang 把初始化列表暴露为"引用字段的 MemberRef 游标 +
             * 同级后随初始化表达 式"（实测：引用/const
             * 指针/裸指针/花括号/遮蔽同名同形态，值字
             * 段空圆括号实体化为默认构造调用），配对在 function() 的构造函数子
             * 循环里完成；基类/委托初始化是 TypeRef 形态天然不入本臂。
             */
            void ctor_shell_field_init(
                const CXCursor& field,
                const CXCursor& init,
                const Ctx&      ctx);

            /**
             * @brief 断链 2b：operator= 调用形态的壳槽写侧穿透。
             *
             * @internal p_impl_ = {p} / p_impl_ = std::move(p_impl) 在 AST 是
             * operator= 调用（非 BinaryOperator，assignment() 天然不见），此前
             * 整层无采集。LHS 是槽载体（字段/局部变量）且静态类型命中指针式壳
             * 时 RHS 的 pointee 证据落槽；LHS 非壳（宿主类整体赋值，如
             * Holder::operator=(T*)）不采——字段写入由运算符体内的同形态穿透覆
             * 盖（体在另一 TU 亦然，@fnv 跨域别名 + 实参→形参传播天然跨 TU）。
             */
            void operator_assign_shell_store(const CXCursor& c, const Ctx& ctx);

            /**
             * @brief 指针式壳的 Attach 形写回（v.Attach(e) -> v 槽
             * pointee）。
             *
             * @internal 判据：被调用方法（pattern 归一，非静态
             * CXXMethod）恰一个 T* 形参，且其所属类模板 pattern
             * 是指针式壳——该位实参即 pointee 证据，交给 hint_from_expr
             * 递归保级；接收者槽：字段以声明记录为
             * 所有者（receiver_owner_key），局部变量以函数为所有者。非存储型
             * T* 方法（Sink::Write 反例）的残余风险 = 接收者槽多一条 Medium 候
             * 选，只增不减方向，与参考语料 Attach/智能指针 reset 家族收益权衡后
             * 收录（判据面：operator-> + T* 存储字段已挡容器）。
             */
            void shell_attach_call(
                const CallSiteRec& rec,
                const CXCursor&    c,
                const CXCursor&    ref,
                const Ctx&         ctx);

            /**
             * @brief iid 锁调用（QI(令牌, &out) 形态）的出参槽接口级证据。
             *
             * @internal 模板实参直取为出参槽接口级类型（QI 契约：写入对象
             *           必是实现该接口的某个类）——接口键入槽后由 propagate
             *           的派生闭包展开成实现族并集，实现族恰一时决议端收敛
             *           唯一、多实现停 may（零误连纪律）。判据纯结构：iid
             *           令牌位（零值实参模板调用 + 接口性第 0 模板实参 +
             *           记录值/引用形参）与出参方向位（双剥恰两层、
             *           最深 pointee 不限记录——void 双指针的 QI 出参位在
             *           射程）分立扫描；出参位实参槽可寻址才发。
             */
            void iid_lock_call(
                const CallSiteRec& rec,
                const CXCursor&    c,
                const Ctx&         ctx);
        };

        bool WalkerHint::consume_outparam_writeback(
            const CXCursor&              c,
            const std::vector<CXCursor>& kids,
            const CXCursor&              rhs,
            std::vector<std::string>     keys,
            const std::string&           related_var,
            const std::string&           related_key,
            const Ctx&                   ctx)
        {
            const CXCursor deref_lhs = unwrap_expr(kids[0]);
            if (cg::clang::kind(deref_lhs) != CXCursor_UnaryOperator)
            {
                return false;
            }
            const std::vector<std::string> lhs_tokens =
                cg::clang::token_spellings(deref_lhs);
            const std::vector<CXCursor> lhs_kids = direct_children(deref_lhs);
            if (lhs_tokens.empty() || lhs_tokens.front() != "*"
                || lhs_kids.empty())
            {
                return false;
            }
            const auto slot = slot_ref_of(unwrap_expr(lhs_kids.front()));
            if (!slot.has_value() || slot->var_name.empty())
            {
                // `*v.Put() = e`：解引用目标是取址方法判据返回的
                // T**，接收者 v 命中本函数构造期登记的出参壳绑定表时，
                // 写回行补采到绑定的出参槽（与 v.Set(e) 同语义）。判据与
                // 发射见 outparam_addressof_writeback；形态命中与否都终
                // 结本语句（调用结果不是槽）。
                outparam_addressof_writeback(
                    unwrap_expr(lhs_kids.front()),
                    keys,
                    related_var,
                    related_key,
                    ctx);
                return true;
            }
            Confidence       conf = Confidence::Medium;
            std::string_view reason = "out_param_flow";
            if (cg::clang::kind(strip_casts(rhs)) == CXCursor_CXXThisExpr
                && !ctx.record_key.empty())
            {
                keys.assign(1, ctx.record_key);
                conf = Confidence::Low;
                reason = "out_param_this";
            }
            const cg::clang::SourceLocation dloc = cg::clang::location(c);
            const std::string               dfile = norm(dloc);
            if (!ctx.fn_key.empty() && under_roots(dfile, opt))
            {
                TypeHintRec hint = make_hint(
                    slot->owner_key.empty() ? ctx.fn_key : slot->owner_key,
                    slot->var_name,
                    dloc);
                hint.type_keys = keys;
                hint.source = HintSource::OutParamFlow;
                hint.confidence = conf;
                hint.fallback_reason = std::string{reason};
                if (keys.empty())
                {
                    hint.related_var = related_var;
                    hint.related_key = related_key;
                }
                emit_hint(std::move(hint));
            }
            return true;
        }

        void WalkerHint::emit_function_seed(
            const std::string&               owner_key,
            const std::string&               var,
            const cg::clang::SourceLocation& loc,
            const std::string&               target,
            const Confidence                 confidence,
            const std::string_view           fallback_reason)
        {
            TypeHintRec hint = make_hint(owner_key, var, loc);
            hint.type_keys = {target};
            hint.source = HintSource::AddressOfObject;
            hint.confidence = confidence;
            hint.fallback_reason = std::string{fallback_reason};
            emit_hint(std::move(hint));
        }

        void WalkerHint::hint_from_expr(
            const CXCursor&    expr,
            const std::string& owner,
            const std::string& var,
            const std::string& file,
            int                line,
            int                col,
            const std::string& fn_key)
        {
            const CXCursorKind outer_kind = cg::clang::kind(expr);
            const CXCursor     inner = unwrap_expr(expr);
            if (cg::clang::kind(inner) != outer_kind)
            {
                hint_from_expr(inner, owner, var, file, line, col, fn_key);
                return;
            }
            if (const std::string target = function_target_key(expr);
                !target.empty())
            {
                emit_function_seed(
                    owner,
                    var,
                    cg::clang::SourceLocation{
                        file,
                        static_cast<unsigned>(line),
                        static_cast<unsigned>(col)},
                    target,
                    Confidence::High,
                    "fn_target_seed");
                return;
            }
            if (is_callable_type(expr))
            {
                const CXCursor wrapped = identity_wrapper_operand(expr);
                if (!cg::clang::equal_cursors(wrapped, expr))
                {
                    hint_from_expr(
                        wrapped,
                        owner,
                        var,
                        file,
                        line,
                        col,
                        fn_key);
                    return;
                }
            }
            // 转型声称行：与既有转型臂/别名行并行
            // 落库（行键含 source，天然不冲突），类型只在传播终态槽为空时
            // 填入——有更强证据的站点行为不变。入口闸前移：非转型/非包装
            // 表达式一次 kind 读取即早退。
            if (cast_claim_shape(outer_kind))
            {
                if (const std::string claim = cast_claim_target(expr);
                    !claim.empty())
                {
                    TypeHintRec cast_hint;
                    cast_hint.owner_key = owner;
                    cast_hint.var_name = var;
                    cast_hint.file = file;
                    cast_hint.line = line;
                    cast_hint.col = col;
                    cast_hint.type_keys.assign(1, claim);
                    cast_hint.source = HintSource::CastTarget;
                    cast_hint.confidence = Confidence::Low;
                    cast_hint.fallback_reason =
                        std::string{source_name(HintSource::CastTarget)};
                    emit_hint(std::move(cast_hint));
                }
            }
            const CXCursorKind k = outer_kind;
            TypeHintRec        hint;
            hint.owner_key = owner;
            hint.var_name = var;
            hint.file = file;
            hint.line = line;
            hint.col = col;
            hint.static_types = expr_type_keys(expr);
            auto with_source = [&](HintSource s, Confidence c)
            {
                hint.source = s;
                hint.confidence = c;
                if (hint.fallback_reason.empty())
                {
                    hint.fallback_reason = std::string{source_name(s)};
                }
                emit_hint(hint);
            };
            switch (k)
            {
            case CXCursor_CXXNewExpr:
                hint.type_keys = expr_type_keys(expr);
                with_source(HintSource::DirectNew, Confidence::High);
                return;
            case CXCursor_InitListExpr:
            {
                // 指针式壳的花括号构造（Box b = {p}; / return {p};）：落点
                // 槽的消费语义是 pointee（与构造穿透同款惯例），壳自身静
                // 态类型绝不能当动态证据——单非类型子穿透递归保级，其余
                // （空/多元素）整档 no-op，阻断 DirectAggregate 兜底把壳
                // 类型灌进壳槽（宁漏勿猜）。
                if (typed_pointer_shell(expr))
                {
                    std::vector<CXCursor> real;
                    for (const CXCursor& op : direct_children(expr))
                    {
                        if (!is_type_ref(op))
                        {
                            real.push_back(op);
                        }
                    }
                    if (real.size() == 1)
                    {
                        hint_from_expr(
                            unwrap_expr(strip_casts(real.front())),
                            owner,
                            var,
                            file,
                            line,
                            col,
                            fn_key);
                    }
                    return;
                }
                hint.type_keys = expr_type_keys(expr);
                with_source(HintSource::DirectAggregate, Confidence::High);
                return;
            }
            case CXCursor_ConditionalOperator:
                // 分支合流：各分支动态类型的并集；多候选在传播阶段统一
                // cap 到 low，绝不挑一个分支。原因保留合流来源，避免
                // 多类型时被误标成 param_flow_multiple。
                hint.type_keys = expr_type_keys(expr);
                hint.fallback_reason = "conditional_merge";
                with_source(HintSource::DirectAggregate, Confidence::Medium);
                return;
            case CXCursor_CXXStaticCastExpr:
            case CXCursor_CXXDynamicCastExpr:
            case CXCursor_CXXFunctionalCastExpr:
            case CXCursor_CXXConstCastExpr:
            case CXCursor_CXXReinterpretCastExpr:
            {
                // 指针式壳转型/构造（Box`<P>`(raw) 等函数式转型形态）：目标
                // pattern 的 operator-> 含 type-parameter-（与构造穿透
                // 同一判据）——
                // 壳对象不是动态类型证据，穿透唯一操作数递归保级。
                if (casts_to_pointer_shell(expr))
                {
                    std::vector<CXCursor> real;
                    for (const CXCursor& op : direct_children(expr))
                    {
                        if (!is_type_ref(op))
                        {
                            real.push_back(op);
                        }
                    }
                    if (real.size() == 1)
                    {
                        hint_from_expr(
                            real.front(),
                            owner,
                            var,
                            file,
                            line,
                            col,
                            fn_key);
                    }
                    return;
                }
                // 转型目标只有在可证明的向下转型时才由 expr_type_keys
                // 保留；其余情形只记录操作数的传播边（变量别名 / 返回槽），
                // 由传播（函数内/全局）从真实动态证据取得类型。
                hint.type_keys = expr_type_keys(expr);
                hint.related_var =
                    is_callable_type(expr)
                        ? flow_value_of(expr, owner, fn_key).related_var
                        : ref_var_name(expr);
                hint.related_key = call_result_key(expr);
                if (hint.related_var.empty() && hint.related_key.empty()
                    && hint.type_keys.empty())
                {
                    return;
                }
                // 操作数自身有动态证据才是 Medium；只有可证明向下转型的
                // 目标类型（或仅一条传播边）一律从 Low 起，绝不抬成
                // Medium。
                const bool operand_has_evidence =
                    !expr_type_keys(strip_casts(expr)).empty();
                with_source(
                    HintSource::CastDown,
                    operand_has_evidence ? Confidence::Medium
                                         : Confidence::Low);
                return;
            }
            case CXCursor_UnaryOperator:
            {
                const std::vector<std::string> toks =
                    cg::clang::token_spellings(expr);
                if (!toks.empty() && toks.front() == "&")
                {
                    hint.type_keys = expr_type_keys(expr);
                    with_source(HintSource::AddressOfObject, Confidence::High);
                    return;
                }
                break;
            }
            case CXCursor_DeclRefExpr:
            {
                hint.related_var =
                    is_callable_type(expr)
                        ? flow_value_of(expr, owner, fn_key).related_var
                        : ref_var_name(expr);
                if (!hint.related_var.empty())
                {
                    with_source(HintSource::LocalCopy, Confidence::Medium);
                    return;
                }
                break;
            }
            case CXCursor_CallExpr:
                hint_from_call(
                    expr,
                    owner,
                    var,
                    file,
                    line,
                    col,
                    fn_key,
                    hint,
                    with_source);
                return;
            default:
                break;
            }
            // 无动态证据：不产线索（静态类型仍由 Declared 线索承载）。
        }

        void WalkerHint::ctor_shell_field_init(
            const CXCursor& field,
            const CXCursor& init,
            const Ctx&      ctx)
        {
            if (ctx.fn_key.empty())
            {
                return;
            }
            const std::string owner =
                record_key_of_decl(cg::clang::semantic_parent(field));
            const std::string var = cg::clang::spelling(field);
            if (owner.empty() || var.empty())
            {
                return;
            }
            const cg::clang::SourceLocation loc = cg::clang::location(init);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt))
            {
                return;
            }
            if (!typed_pointer_shell(field))
            {
                ctor_plain_field_init(owner, var, loc, init, ctx);
                return;
            }
            const auto [alias, hint_expr] = shell_store_rhs(init, ctx);
            if (!alias.empty())
            {
                TypeHintRec hint = make_hint(owner, var, loc);
                hint.source = HintSource::FieldFlow;
                hint.confidence = Confidence::Medium;
                hint.fallback_reason = "ctor_init_flow";
                hint.related_var = alias;
                emit_hint(std::move(hint));
                return;
            }
            if (!cg::clang::is_null(hint_expr))
            {
                hint_from_expr(
                    hint_expr,
                    owner,
                    var,
                    file,
                    static_cast<int>(loc.line),
                    static_cast<int>(loc.column),
                    ctx.fn_key);
            }
        }

        void WalkerHint::operator_assign_shell_store(
            const CXCursor& c,
            const Ctx&      ctx)
        {
            if (ctx.fn_key.empty())
            {
                return;
            }
            const CXCursor ref = cg::clang::referenced(c);
            if (cg::clang::is_null(ref)
                || cg::clang::spelling(ref) != "operator=")
            {
                return;
            }
            const std::vector<CXCursor> kids = direct_children(c);
            if (kids.size() < 2)
            {
                return;
            }
            const CXCursor     lhs = unwrap_expr(strip_casts(kids.front()));
            const CXCursorKind lk = cg::clang::kind(lhs);
            if ((lk != CXCursor_MemberRefExpr && lk != CXCursor_DeclRefExpr)
                || !typed_pointer_shell(lhs))
            {
                return;
            }
            const FlowDestination dest = flow_destination_of(lhs, ctx.fn_key);
            if (dest.owner_key.empty() || dest.var_name.empty())
            {
                return;
            }
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt))
            {
                return;
            }
            const bool is_field = dest.is_field;
            const auto [alias, hint_expr] = shell_store_rhs(kids.back(), ctx);
            if (!alias.empty())
            {
                TypeHintRec hint =
                    make_hint(dest.owner_key, dest.var_name, loc);
                hint.source =
                    is_field ? HintSource::FieldFlow : HintSource::LocalCopy;
                hint.confidence = Confidence::Medium;
                hint.fallback_reason =
                    is_field ? "field_flow" : "local_assignment_single";
                hint.related_var = alias;
                emit_hint(std::move(hint));
                return;
            }
            if (!cg::clang::is_null(hint_expr))
            {
                hint_from_expr(
                    hint_expr,
                    dest.owner_key,
                    dest.var_name,
                    file,
                    static_cast<int>(loc.line),
                    static_cast<int>(loc.column),
                    ctx.fn_key);
            }
        }

        void WalkerHint::shell_attach_call(
            const CallSiteRec& rec,
            const CXCursor&    c,
            const CXCursor&    ref,
            const Ctx&         ctx)
        {
            if (rec.receiver_name.empty() || ctx.fn_key.empty())
            {
                return;
            }
            const CXCursor pattern_fn = pattern_function_of(ref);
            if (cg::clang::kind(pattern_fn) != CXCursor_CXXMethod
                || cg::clang::is_static_method(pattern_fn))
            {
                return;
            }
            const CXCursor cls = pattern_class_of(ref);
            if (cg::clang::is_null(cls) || !is_pointer_shell_cached(cls))
            {
                return;
            }
            const int pos = single_tp_pointer_param(pattern_fn, cls);
            if (pos < 0)
            {
                return;
            }
            const std::vector<CXCursor> kids = direct_children(c);
            if (static_cast<std::size_t>(pos) + 1 >= kids.size())
            {
                return;
            }
            const CXCursor    value = identity_wrapper_operand(kids[1 + pos]);
            const std::string owner = rec.receiver_owner_key.empty()
                                          ? ctx.fn_key
                                          : rec.receiver_owner_key;
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            hint_from_expr(
                value,
                owner,
                rec.receiver_name,
                norm(loc),
                static_cast<int>(loc.line),
                static_cast<int>(loc.column),
                ctx.fn_key);
        }

        void WalkerHint::iid_lock_call(
            const CallSiteRec& rec,
            const CXCursor&    c,
            const Ctx&         ctx)
        {
            if (ctx.fn_key.empty())
            {
                return;
            }
            const CXCursor raw = cg::clang::referenced(c);
            if (cg::clang::is_null(raw)
                || (cg::clang::kind(raw) != CXCursor_FunctionDecl
                    && cg::clang::kind(raw) != CXCursor_CXXMethod))
            {
                return;
            }
            const std::vector<CXCursor> params = param_decls_of(raw);
            const std::vector<CXCursor> kids = direct_children(c);
            if (params.empty() || kids.size() < 3)
            {
                return;
            }
            // iid 令牌位扫描：命中即得接口记录。
            CXCursor iface{};
            for (std::size_t i = 0; i < params.size() && i + 1 < kids.size();
                 ++i)
            {
                iface = is_iid_token_of(
                    identity_wrapper_operand(kids[i + 1]),
                    params[i]);
                if (!cg::clang::is_null(iface))
                {
                    break;
                }
            }
            if (cg::clang::is_null(iface))
            {
                return;
            }
            const std::string iface_key = record_key_of_decl(iface);
            if (iface_key.empty())
            {
                return; // 界外接口：槽证据无处落
            }
            // 出参方向位：双剥成功即可（void** 不限记录）。
            for (std::size_t j = 0; j < params.size() && j + 1 < kids.size();
                 ++j)
            {
                if (!cg::clang::canonical_pointee_spelling(params[j], 2)
                         .has_value()
                    || cg::clang::canonical_pointee_spelling(params[j], 3)
                           .has_value())
                {
                    continue;
                }
                if (j >= rec.arg_vars.size())
                {
                    continue;
                }
                std::string target_owner;
                std::string target_var;
                if (!rec.arg_vars[j].empty())
                {
                    const std::string& anchor = rec.arg_vars[j];
                    target_owner = ctx.fn_key;
                    target_var = anchor;
                    if (anchor.starts_with(field_slot_prefix))
                    {
                        const auto field = decode_field_slot(anchor);
                        if (field.has_value())
                        {
                            target_owner = field->first;
                            target_var = field->second;
                        }
                    }
                }
                else
                {
                    // 取址槽回退锚（壳上的 void** 出参位方法，如经
                    // reinterpret_cast 转发 T** 的形态——取址方法判据天然拒
                    // 绝、arg_vars 为空）：零值实参成员调用、结果
                    // canonical 双剥可解、接收者可寻址时锚定接收者槽。
                    // 语义与 X.Put() 同源（接收者槽的地址传入出参位）。
                    const CXCursor arg =
                        j + 1 < kids.size()
                            ? unwrap_expr(strip_casts(kids[j + 1]))
                            : CXCursor{};
                    if (cg::clang::kind(arg) != CXCursor_CallExpr)
                    {
                        continue;
                    }
                    const CXCursor m = cg::clang::referenced(arg);
                    if (cg::clang::is_null(m)
                        || cg::clang::kind(m) != CXCursor_CXXMethod
                        || !cg::clang::canonical_result_pointee_spelling(m, 2)
                                .has_value())
                    {
                        continue;
                    }
                    std::size_t non_type = 0;
                    for (const CXCursor& kid : direct_children(arg))
                    {
                        if (!is_type_ref(kid))
                        {
                            ++non_type;
                        }
                    }
                    if (non_type != 1)
                    {
                        continue; // 恰被调表达式一个非类型子（零值实参）
                    }
                    const std::vector<CXCursor> mk = direct_children(arg);
                    if (mk.empty()
                        || cg::clang::kind(unwrap_expr(mk.front()))
                               != CXCursor_MemberRefExpr)
                    {
                        continue;
                    }
                    const std::vector<CXCursor> member_kids =
                        direct_children(unwrap_expr(mk.front()));
                    if (member_kids.empty())
                    {
                        continue;
                    }
                    const ReceiverInfo ri =
                        describe_receiver(member_kids.front());
                    if (ri.name.empty() || ri.name == "this")
                    {
                        continue;
                    }
                    target_owner =
                        ri.owner_key.empty() ? ctx.fn_key : ri.owner_key;
                    target_var = ri.name;
                }
                if (target_var.empty())
                {
                    continue;
                }
                const cg::clang::SourceLocation loc = cg::clang::location(c);
                const std::string               file = norm(loc);
                if (!under_roots(file, opt))
                {
                    return;
                }
                // 声明面伴随行：iid 把出参槽的可证静态面锁到接口级——
                // 族并集写回按此面裁剪（QI 巨族的 may 并集被界外裁掉，
                // 只留接口实现族；实现族 >1 时多候选停 may）。
                // iid 锁行发射熔断：真库（687 TU 全量）实测本函数与
                // As 形态发射的行令传播后写库段稳定段错误（exit 139，
                // 五次复现；发射全关的对照全量成功——隔离实验三角定
                // 位到发射层，接口闭包实测最大 25 排除规模因素，根因
                // 待定位）。按"拿不准的形态宁可不开闸"纪律熔断：判定
                // 判据保留（闸门逻辑零改动），两行不发射，qi 展开与
                // As 调用形态（recv.As<IFace>(IidOf<IFace>())）的射程
                // 暂缓。根因定位后解除本熔断。
                TypeHintRec face = make_hint(target_owner, target_var, loc);
                face.static_types = {iface_key};
                // emit_hint(std::move(face));
                TypeHintRec hint = make_hint(target_owner, target_var, loc);
                hint.type_keys = {iface_key};
                hint.source = HintSource::OutParamFlow;
                hint.confidence = Confidence::Medium;
                hint.fallback_reason = "qi_iid_lock";
                // emit_hint(std::move(hint));
            }
        }

    } // namespace collect_detail

} // namespace cg::analysis
