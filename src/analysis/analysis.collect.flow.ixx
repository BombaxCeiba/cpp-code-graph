/**
 * @module cg.analysis.collect.flow
 *
 * @brief 走查器继承链的赋值与局部变量层：赋值语句、局部与全局变量声明、
 *        容器写集、转型声称与容器元素流线索。类 WalkerFlow 继承
 *        WalkerEvidence。
 */
export module cg.analysis.collect.flow;

import std;
import cg.clang.capi.model;
import cg.clang.capi.cursor;
import cg.analysis.model;
import cg.analysis.collect.common;
import cg.analysis.collect.evidence;

export namespace cg::analysis
{

    namespace collect_detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct WalkerFlow : public WalkerEvidence
        {
            using WalkerEvidence::WalkerEvidence;

            /** @brief 转型声称线索的发射：声称、所有者、变量名都非空时发一条
             *        低置信的 CastTarget 线索。
             */
            void emit_cast_claim(
                const cg::clang::SourceLocation& loc,
                const std::string&               cast_claim,
                const std::string&               owner,
                const std::string&               var)
            {
                if (cast_claim.empty() || owner.empty() || var.empty())
                {
                    return;
                }
                TypeHintRec hint = make_hint(owner, var, loc);
                hint.type_keys.assign(1, cast_claim);
                hint.source = HintSource::CastTarget;
                hint.confidence = Confidence::Low;
                hint.fallback_reason =
                    std::string{source_name(HintSource::CastTarget)};
                emit_hint(std::move(hint));
            }

            /**
             * @brief 赋值语句：字段写入记为 FieldFlow，局部重赋值记为
             * LocalCopy。
             *
             * @internal RHS 没有可直接推出的动态类型时，仍记录 related_var /
             * related_key（指针变量别名、返回指针的调用），由传播阶段（函数内/
             * 全局）解析；绝
             * 不把静态类型当动态证据。字段线索 owner 是记录，由接收者在
             * propagate 中按记录槽查找。多写入在槽级合并取并集。
             */
            void assignment(const CXCursor& c, const Ctx& ctx);

            void local_var(const CXCursor& c, const Ctx& ctx);

            /**
             * @brief 容器写集：push_back/insert/assign 等调用把值实参的
             *        动态证据递归保级地落进 "#elem:`<容器>`" 槽。
             *
             * @internal 声明期闸门（elem_slots_）在先，最坏 no-op。std 容器
             * 方法定义在系统头（libc++/libstdc++/MSVC STL），其 referenced
             * 的 ref 永远过不了 call_site 对被调用者的 under_roots 守卫——
             * 故本函数由 call_site 在该守卫之前调用，接收者与被调用者名自行
             * 组装（不依赖 CallSiteRec），命中（callee 名在写集表且接收者槽
             * 已登记）即拦截并返回 true：容器方法调用不是用户间接调用。未
             * 命中（项目内同名方法等）返回 false 交回正常调用点路径。assign
             * 的区间拷贝形态（assign(src.begin(), src.end())）识别为元素槽
             * 拷贝流——源容器取自迭代器工厂调用的对象表达式；assign(n, v)
             * 填充形态取值实参 1。insert 按实参数区分关联容器（1 实参，值
             * 位 0）与顺序容器（2 实参，值位 1）双形态；迭代器区间插入
             * （>2 实参）不处理。值证据经 hint_from_expr 递归保级（new 保持
             * DirectNew High；智能指针壳构造经穿透判据/名义档剥壳）。
             */
            [[nodiscard]]
            bool container_write_site(const CXCursor& c, const Ctx& ctx);
        };

        void WalkerFlow::assignment(const CXCursor& c, const Ctx& ctx)
        {
            // AST 判定赋值：LHS/RHS 是 BinaryOperator 的前两个表达式子，
            // 不能用 token 下标（`this->p = ...` 的 "=" 不在第 1 位）。
            // 运算符按 opcode 判（'=='/'<=' 是别的 opcode，圆括号内嵌
            // 的赋值属于子表达式自己的 BinaryOperator）——opcode 是
            // Sema 建树的权威判定，不经源码词法化，宏展开的 extent
            // 错位碰不到它。
            const std::vector<CXCursor> kids = direct_children(c);
            if (kids.size() < 2)
            {
                return;
            }
            if (cg::clang::binary_opcode(c) != CX_BO_Assign)
            {
                return;
            }
            const CXCursor rhs = kids[1];
            record_binary_assign_storage(c, kids);
            // 转型声称目标：RHS 三通道（类型键/
            // 别名/返回槽）全空时仍可能是转型声称形态（如
            // `arg1 = reinterpret_cast<I*>(argp1)` 的 SWIG 解包、
            // `p = (I*)opaque();`），声称行独立于三通道发射——槽终态为空
            // 才由传播侧填入。入口闸前移：非转型/非包装 RHS 一次 kind
            // 读取即早退，不进判定函数。
            std::string cast_claim;
            if (cast_claim_shape(cg::clang::kind(rhs)))
            {
                cast_claim = cast_claim_target(rhs);
            }
            const FlowDestination dest =
                flow_destination_of(kids[0], ctx.fn_key);
            const std::string dest_owner =
                dest.owner_key.empty() ? ctx.fn_key : dest.owner_key;
            const bool      callable_dest = is_callable_type(kids[0]);
            const FlowValue flow =
                callable_dest ? flow_value_of(rhs, dest_owner, ctx.fn_key)
                              : FlowValue{};
            std::string related_var =
                callable_dest ? flow.related_var : ref_var_name(rhs);
            // 断链 1（赋值侧）：RHS 是透传 getter 调用（*pp = p.Get() /
            // x.f = q.Get()）时槽引用取 getter 接收者——值 = 壳实例槽的
            // pointee（getter 的 pattern #ret 恒空，@fn 返回边是死路）。
            if (related_var.empty())
            {
                const CXCursor obj =
                    passthrough_getter_object(unwrap_expr(strip_casts(rhs)));
                if (!cg::clang::is_null(obj))
                {
                    const ReceiverInfo ri = describe_receiver(obj);
                    if (!ri.name.empty() && ri.name != "this")
                    {
                        related_var =
                            ri.owner_key.empty()
                                ? ri.name
                                : encode_field_slot(ri.owner_key, ri.name);
                    }
                }
            }
            // RHS 是裸全局变量引用时拷贝流编码携带全局域（裸名在
            // propagate 的同域解析找不到 variable||name|file 全局行）；
            // 已带域的编码（@fld / #elem）与取址形态不重编码。
            {
                const CXCursor rhs_ref = unwrap_expr(strip_casts(rhs));
                if (cg::clang::kind(rhs_ref) == CXCursor_DeclRefExpr
                    && !related_var.empty()
                    && related_var.find('|') == std::string::npos
                    && related_var.find(':') == std::string::npos)
                {
                    const std::string gk_raw = resolve_slot_owner(rhs_ref);
                    if (!gk_raw.empty())
                    {
                        related_var = encode_global_slot(gk_raw, related_var);
                    }
                }
            }
            const std::string related_key =
                (callable_dest && !flow.related_key.empty())
                    ? flow.related_key
                    : call_result_key(rhs);
            std::vector<std::string> keys = expr_type_keys(rhs);
            // 取址 seed（形态 1/4 存储）：q = &f / this->cb = &f
            // 时把函数 目标 key 作为槽的类型集元素（泛化允许函数 key
            // 流动），下游 indirect 消费按槽取目标。RHS
            // 取值表达式不透（经变量中转是槽 传播的活，宁漏勿猜）。
            if (keys.empty() && !ctx.fn_key.empty())
            {
                const std::string fn_target =
                    callable_dest ? flow.target_key : function_target_key(rhs);
                if (!fn_target.empty())
                {
                    keys.assign(1, fn_target);
                }
            }
            // 容器下标写（形态 3 注册表）：判据与发射见
            // consume_container_index_write；形态命中即终结本语句（下标写
            // 不是指针/字段线索，不落下方任何路径）。
            if (consume_container_index_write(c, kids, rhs, ctx))
            {
                return;
            }
            // 件三（逃逸集·写侧）：判据与发射见 consume_escaped_store；
            // 形态命中即终结本语句（下标写不走字段/局部槽路径）。
            if (consume_escaped_store(c, kids, rhs, ctx))
            {
                return;
            }
            // LHS 解引用 = 出参写回（*pp = e / *obj.pp_field =
            // e）。 判据与发射见 consume_outparam_writeback；"*"
            // 赋值形态命中即 终结本语句，非赋值语义（*p += …
            // 之类）落回下文并因 LHS 非 DeclRefExpr/MemberRefExpr
            // 自然不产线索。
            if (consume_outparam_writeback(
                    c,
                    kids,
                    rhs,
                    keys,
                    related_var,
                    related_key,
                    ctx))
            {
                return;
            }
            if (cast_claim.empty() && keys.empty() && related_var.empty()
                && related_key.empty())
            {
                return;
            }
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt))
            {
                return;
            }
            if (dest.is_field)
            {
                TypeHintRec hint =
                    make_hint(dest.owner_key, dest.var_name, loc);
                hint.type_keys = keys;
                hint.source = HintSource::FieldFlow;
                hint.confidence = Confidence::Medium;
                hint.fallback_reason = "field_flow";
                if (keys.empty())
                {
                    hint.related_var = related_var;
                    hint.related_key = related_key;
                }
                emit_hint(std::move(hint));
                emit_cast_claim(loc, cast_claim, dest.owner_key, dest.var_name);
                return;
            }
            if (dest.is_elem || dest.owner_key.empty() || dest.var_name.empty())
            {
                return;
            }
            const std::string& name = dest.var_name;
            const std::string& owner = dest.owner_key;
            emit_cast_claim(loc, cast_claim, owner, name);
            // 容器拷贝赋值（容器元素局部拷贝流）：`b = a;` 时元素槽随对象
            // 一起继承源元素槽；仅同域变量/字段源（返回容器不走元素流，
            // 返回槽类型是容器对象而非元素）。容器对象的静态模板键不是
            // 元素证据（与 hint_from_expr 对 operator 调用的原则一致），
            // 元素流独立于 keys 通道发射。
            if (related_key.empty() && !related_var.empty()
                && elem_slot_registered(owner, name))
            {
                emit_container_elem_flow(
                    loc,
                    owner,
                    std::string{container_elem_slot_prefix} + name,
                    related_var);
            }
            if (keys.empty())
            {
                // 指针别名 `q = p;` 或返回槽 `p = make();`：只记录传播边，
                // 动态类型由传播（函数内/全局）从源槽取得。
                TypeHintRec hint = make_hint(owner, name, loc);
                hint.source = related_key.empty() ? HintSource::LocalCopy
                                                  : HintSource::ReturnFlow;
                hint.confidence = Confidence::Medium;
                hint.fallback_reason = related_key.empty()
                                           ? "local_assignment_single"
                                           : "return_flow";
                hint.related_var = related_var;
                hint.related_key = related_key;
                emit_hint(std::move(hint));
                return;
            }
            TypeHintRec hint = make_hint(owner, name, loc);
            hint.type_keys = keys;
            hint.source = HintSource::LocalCopy;
            hint.confidence = Confidence::Medium;
            hint.fallback_reason = "local_assignment_single";
            emit_hint(std::move(hint));
        }

        void WalkerFlow::local_var(const CXCursor& c, const Ctx& ctx)
        {
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt))
            {
                return;
            }
            const std::string var = cg::clang::spelling(c);
            if (var.empty())
            {
                return;
            }
            if (cross_fn_body_decl(c))
            {
                return;
            }
            if (ctx.fn_key.empty())
            {
                // 全局/命名空间级 VarDecl（TU 顶层 visit 无函数域）——
                // 函数域路径（declared hint/def/取出继承）不适用，但全局
                // 容器元素槽在此注册（跨函数注册表形态：reg 写/fire 读的
                // 槽基础）。owner 用 variable||name|file（global_var_key_of
                // 对局部形态返回空、此处必为全局）。
                const std::string gk = global_var_key_of(c);
                if (is_std_container(c))
                {
                    const std::string ek = container_elem_key(c);
                    if (!gk.empty())
                    {
                        register_container_elem(
                            gk,
                            var,
                            ek,
                            loc,
                            ek.empty() && container_elem_is_callable(c));
                    }
                }
                // 全局 MPtr/函数指针变量初始化（gp = &C::m 形态）——
                // 目标行落全局域自身槽（局部形态的 def 在下方 fn_target 分
                // 支，全局无函数域走此对称路径），供字段/局部拷贝流经
                // @gvar 编码跨域 join。
                if (!gk.empty())
                {
                    if (const std::optional<CXCursor> init = init_expr_of(c))
                    {
                        const std::string fn_target = function_target_key(
                            identity_wrapper_operand(*init));
                        if (!fn_target.empty())
                        {
                            emit_function_seed(
                                gk,
                                var,
                                loc,
                                fn_target,
                                Confidence::Medium,
                                "global_init");
                        }
                    }
                }
                return;
            }
            const std::string static_key = declared_type_key(c);
            // 局部壳变量（TPtr<T> box; 形态）追加 pointee 实参 key——
            // 界外壳自身 key 为空时由实参独自承载静态面（与
            // describe_receiver 的接收者剥壳同口径）。
            const std::string shell_pointee = shell_pointee_key(c);
            if (!static_key.empty() || !shell_pointee.empty())
            {
                TypeHintRec hint = make_hint(ctx.fn_key, var, loc);
                if (!static_key.empty())
                {
                    hint.static_types.push_back(static_key);
                }
                if (!shell_pointee.empty())
                {
                    hint.static_types.push_back(shell_pointee);
                }
                emit_hint(std::move(hint));
            }
            const std::optional<CXCursor> init = init_expr_of(c);
            // 声明期容器元素槽：std 容器 + 元素可解析才登记；元素
            // 类型只进 static_types（动态证据一律来自写集/拷贝流）；元素
            // 是函数指针/std::function 时无静态 key，gate_only 登记闸门
            // （目标集来自下标写入/写集的动态证据）。
            if (is_std_container(c))
            {
                const std::string ek = container_elem_key(c);
                register_container_elem(
                    ctx.fn_key,
                    var,
                    ek,
                    loc,
                    ek.empty() && container_elem_is_callable(c));
            }
            // 容器下标取（形态 3）：auto h = c[k]; ——判据与发射见
            // emit_elem_index_read。
            if (init)
            {
                const CXCursor init_cur = unwrap_expr(*init);
                if (cg::clang::kind(init_cur) == CXCursor_CallExpr)
                {
                    emit_elem_index_read(init_cur, ctx, var, loc);
                }
            }
            // 初始化表达式：最后一个表达式子（跳过类型/属性引用，见
            // init_expr_of）。
            if (init)
            {
                // 拷贝构造/auto
                // 拷贝（容器元素局部拷贝流）：源是容器变量时，
                // 局部元素槽继承源元素槽（函数内传播经 "#elem:"
                // 引用拷贝）。
                if (elem_slot_registered(ctx.fn_key, var))
                {
                    CXCursor src_expr = *init;
                    // 拷贝构造形态（T dst = src）的 init 是构造调用包装：
                    // 裸引用判空时穿透其唯一非类型子（源容器引用）再判；
                    // 对 DeclRefExpr/初始化列表天然 no-op。
                    if (ref_var_name(src_expr).empty())
                    {
                        std::vector<CXCursor> real;
                        for (const CXCursor& ck : direct_children(src_expr))
                        {
                            if (!is_type_ref(ck))
                            {
                                real.push_back(ck);
                            }
                        }
                        if (real.size() == 1)
                        {
                            src_expr = unwrap_expr(real.front());
                        }
                    }
                    // 源槽名统一经 flow_value_of 解析：全局域 @gvar、跨函
                    // 数 @fnv 编码与恒等转发（std::move/std::forward）剥层
                    // 都在其中完成，与赋值路径同一口径；related_key 非空
                    // 说明源是调用结果，调用结果没有元素槽语义，不发元素
                    // 流。
                    const FlowValue src =
                        flow_value_of(src_expr, ctx.fn_key, ctx.fn_key);
                    if (!src.related_var.empty() && src.related_key.empty())
                    {
                        emit_container_elem_flow(
                            loc,
                            ctx.fn_key,
                            std::string{container_elem_slot_prefix} + var,
                            src.related_var);
                    }
                }
                hint_from_expr(
                    *init,
                    ctx.fn_key,
                    var,
                    file,
                    static_cast<int>(loc.line),
                    static_cast<int>(loc.column),
                    ctx.fn_key);
            }
        }

        bool WalkerFlow::container_write_site(const CXCursor& c, const Ctx& ctx)
        {
            if (ctx.fn_key.empty())
            {
                return false;
            }
            const std::vector<CXCursor> kids = direct_children(c);
            if (kids.empty())
            {
                return false;
            }
            const std::string callee = container_write_method_name(c);
            if (callee.empty())
            {
                return false;
            }
            const CXCursor              callee_expr = unwrap_expr(kids.front());
            const std::vector<CXCursor> member_kids =
                direct_children(callee_expr);
            if (member_kids.empty())
            {
                return false;
            }
            const ReceiverInfo info = describe_receiver(member_kids.front());
            if (info.name.empty())
            {
                return false;
            }
            const std::string receiver_base = info.owner_key;
            const std::string global_base =
                receiver_base.empty()
                    ? resolve_slot_owner(unwrap_expr(member_kids.front()))
                    : std::string{};
            const std::string owner = !receiver_base.empty() ? receiver_base
                                      : !global_base.empty() ? global_base
                                                             : ctx.fn_key;
            if (!elem_slot_registered(owner, info.name))
            {
                return false;
            }
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt))
            {
                return true; // 根外站点：仍拦截（不建调用点），不发证据
            }
            const std::string slot =
                std::string{container_elem_slot_prefix} + info.name;
            // 成员调用：首子是被调用表达式，实参从 1 起。
            std::vector<CXCursor> args;
            for (std::size_t i = 1; i < kids.size(); ++i)
            {
                if (!is_type_ref(kids[i]))
                {
                    args.push_back(kids[i]);
                }
            }
            if (callee == "assign")
            {
                if (args.size() != 2)
                {
                    return true; // assign(il) / 0 实参：无元素证据形态
                }
                const CXCursor head = unwrap_expr(args[0]);
                if (cg::clang::kind(head) == CXCursor_CallExpr)
                {
                    const CXCursor m = cg::clang::referenced(head);
                    if (!cg::clang::is_null(m)
                        && std::ranges::find(
                               ITERATOR_FACTORIES,
                               cg::clang::spelling(m))
                               != std::end(ITERATOR_FACTORIES))
                    {
                        // 区间拷贝：源容器 = 迭代器工厂调用的对象表达式。
                        const std::vector<CXCursor> mkids =
                            direct_children(head);
                        if (!mkids.empty())
                        {
                            const CXCursor iter_expr =
                                unwrap_expr(mkids.front());
                            if (cg::clang::kind(iter_expr)
                                == CXCursor_MemberRefExpr)
                            {
                                const std::vector<CXCursor> obj_kids =
                                    direct_children(iter_expr);
                                if (!obj_kids.empty())
                                {
                                    const FlowValue src = flow_value_of(
                                        obj_kids.front(),
                                        owner,
                                        ctx.fn_key);
                                    if (!src.related_var.empty())
                                    {
                                        emit_container_elem_flow(
                                            loc,
                                            owner,
                                            slot,
                                            src.related_var);
                                    }
                                }
                            }
                        }
                        return true;
                    }
                }
                // 填充形态 assign(n, v)：值实参位 1。
                hint_from_expr(
                    args[1],
                    owner,
                    slot,
                    file,
                    static_cast<int>(loc.line),
                    static_cast<int>(loc.column),
                    ctx.fn_key);
                return true;
            }
            std::size_t value_pos = 0;
            if (callee == "insert")
            {
                if (args.size() == 1)
                {
                    value_pos = 0;
                }
                else if (args.size() == 2)
                {
                    value_pos = 1;
                }
                else
                {
                    return true; // insert(first, last)：无值语义
                }
            }
            else if (callee == "emplace_hint")
            {
                value_pos = 1;
            }
            if (value_pos < args.size())
            {
                hint_from_expr(
                    args[value_pos],
                    owner,
                    slot,
                    file,
                    static_cast<int>(loc.line),
                    static_cast<int>(loc.column),
                    ctx.fn_key);
            }
            return true;
        }

    } // namespace collect_detail

} // namespace cg::analysis
