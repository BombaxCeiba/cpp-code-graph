/**
 * @module cg.analysis.collect.callsite
 *
 * @brief 走查器继承链的调用点层：局部变量、构造调用、容器写集、工具写回、
 *        赋值与调用点采集。类 WalkerCallsite 继承 WalkerHint。
 */
export module cg.analysis.collect.callsite;

import std;
import cg.util;
import cg.clang;
import cg.analysis.model;
import cg.analysis.collect.common;
import cg.analysis.collect.hint;

export namespace cg::analysis
{

    namespace collect_detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct WalkerCallsite : public WalkerHint
        {
            using WalkerHint::WalkerHint;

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

            void call_site(const CXCursor& c, const Ctx& ctx);

            /**
             * @brief 构造调用点（实参 >=1；无接收者、恒非虚）。
             *
             * @internal callee 用 Constructor 引用自身（method_ref_of 的
             * sig_hash 来自其形参拼写）；解析后 SymbolLookup 的 function_like
             * 含 Constructor，全局实参->形参传播与出参回填（callee 写 *pp
             * 的构造注入 形态）天然可用。
             */
            void constructor_call_site(
                const CXCursor&                  c,
                const CXCursor&                  ref,
                const Ctx&                       ctx,
                const cg::clang::SourceLocation& site,
                const std::string&               site_file);

            /**
             * @brief 工具写回调用（f(值, 出参槽) 形态）的写回行补采。
             *
             * @internal 工厂体把出参写回经中转函数（写发生在中转体内、工
             *           厂自己的出参形参槽零行——调用方写回触发永不点火）
             *           的形态：在调用点直接补采 OutParamFlow 行到出参槽实
             *           参的槽。判据纯结构四闸：被调可解析且形参有 P**
             *           出参方向位（签名方向闸）；该位实参槽可寻址（裸名/&x/
             *           取址法锚点）；另一位实参有 pointee 记录证据（壳工厂模
             *           板实参直取/透传接收者/一级指针源）；值记录派生自或
             *           等于出参 pointee（record_derives_from——赋值兼容证
             *           明值属于这个出参位）。任一闸不过不发（宁漏勿猜）。
             */
            void tool_writeback_call(
                const CallSiteRec& rec,
                const CXCursor&    c,
                const Ctx&         ctx);

            /** @brief 容器元素流线索的发射：以容器元素槽为相关变量发一条中等
             *        置信的 ContainerElemFlow 线索。
             */
            void emit_container_elem_flow(
                const cg::clang::SourceLocation& loc,
                const std::string&               owner,
                const std::string&               slot,
                const std::string&               src)
            {
                TypeHintRec hint = make_hint(owner, slot, loc);
                hint.source = HintSource::ContainerElemFlow;
                hint.confidence = Confidence::Medium;
                hint.fallback_reason = "container_elem_flow";
                hint.related_var = encode_container_elem_slot(src);
                emit_hint(std::move(hint));
            }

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

            /**
             * @brief 从成员调用的被调子式提取接收者信息并写入调用点记录。
             *
             * @param rec         待补充接收者字段的调用点记录。
             * @param callee_expr 已解包的被调表达式游标。
             *
             * @internal 仅当 callee_expr 为 MemberRefExpr 且含对象子式时填充
             *           receiver_name、receiver_is_this、receiver_owner_key 与
             *           static_receiver_types；对象子式存在但未解出槽名时置
             *           receiver_is_this 为真（接收者在场未解析语义，避免决议端
             *           误走隐式 this 回退）；无对象子式的裸调用（真隐式 this）
             *           保持 receiver_is_this 为假。
             */
            void apply_member_receiver(
                CallSiteRec&    rec,
                const CXCursor& callee_expr);

            /**
             * @brief 主走查结束后调用共享模板实例走查器，严格两阶段广度优先
             *        走查项目内模板实例函数体，将其中解析为虚方法的调用登记为
             *        虚调用点交给派发分析。
             *
             * @param tu_root 翻译单元根游标。
             */
            void walk_project_template_instances(const CXCursor& tu_root);

            /**
             * @brief 实例函数体里的一个调用表达式若调到虚方法，登记为虚调用点。
             *
             * @param node       调用表达式游标。
             * @param caller_key 所属主模板函数的唯一键。
             */
            void collect_instance_virtual_call(
                const CXCursor&    node,
                const std::string& caller_key);
        };

        void WalkerCallsite::assignment(const CXCursor& c, const Ctx& ctx)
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
            std::string related_var = ref_var_name(rhs);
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
            const std::string        related_key = call_result_key(rhs);
            std::vector<std::string> keys = expr_type_keys(rhs);
            // 取址 seed（形态 1/4 存储）：q = &f / this->cb = &f
            // 时把函数 目标 key 作为槽的类型集元素（泛化允许函数 key
            // 流动），下游 indirect 消费按槽取目标。RHS
            // 取值表达式不透（经变量中转是槽 传播的活，宁漏勿猜）。
            if (keys.empty() && !ctx.fn_key.empty())
            {
                const std::string fn_target = function_target_key(rhs);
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
            const FieldTarget field = field_target_of(kids[0]);
            if (!field.name.empty() && !field.owner_key.empty())
            {
                TypeHintRec hint = make_hint(field.owner_key, field.name, loc);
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
                emit_cast_claim(loc, cast_claim, field.owner_key, field.name);
                return;
            }
            const CXCursor lhs = unwrap_expr(kids[0]);
            if (ctx.fn_key.empty()
                || cg::clang::kind(lhs) != CXCursor_DeclRefExpr)
            {
                return;
            }
            const CXCursor var = cg::clang::referenced(lhs);
            if (cross_fn_body_decl(var))
            {
                return;
            }
            const std::string name = cg::clang::spelling(var);
            if (name.empty())
            {
                return;
            }
            emit_cast_claim(loc, cast_claim, ctx.fn_key, name);
            // 容器拷贝赋值（容器元素局部拷贝流）：`b = a;` 时元素槽随对象
            // 一起继承源元素槽；仅同域变量/字段源（返回容器不走元素流，
            // 返回槽类型是容器对象而非元素）。容器对象的静态模板键不是
            // 元素证据（与 hint_from_expr 对 operator 调用的原则一致），
            // 元素流独立于 keys 通道发射。
            if (related_key.empty() && !related_var.empty()
                && elem_slot_registered(ctx.fn_key, name))
            {
                TypeHintRec hint = make_hint(
                    ctx.fn_key,
                    std::string{container_elem_slot_prefix} + name,
                    loc);
                hint.source = HintSource::ContainerElemFlow;
                hint.confidence = Confidence::Medium;
                hint.fallback_reason = "container_elem_flow";
                hint.related_var = encode_container_elem_slot(related_var);
                emit_hint(std::move(hint));
            }
            if (keys.empty())
            {
                // 指针别名 `q = p;` 或返回槽 `p = make();`：只记录传播边，
                // 动态类型由传播（函数内/全局）从源槽取得。
                TypeHintRec hint = make_hint(ctx.fn_key, name, loc);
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
            TypeHintRec hint = make_hint(ctx.fn_key, name, loc);
            hint.type_keys = keys;
            hint.source = HintSource::LocalCopy;
            hint.confidence = Confidence::Medium;
            hint.fallback_reason = "local_assignment_single";
            emit_hint(std::move(hint));
        }

        void WalkerCallsite::local_var(const CXCursor& c, const Ctx& ctx)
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
                if (is_std_container(c))
                {
                    const std::string gk = global_var_key_of(c);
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
                {
                    const std::string gk = global_var_key_of(c);
                    if (!gk.empty())
                    {
                        const std::vector<CXCursor> iks = direct_children(c);
                        for (auto it = iks.rbegin(); it != iks.rend(); ++it)
                        {
                            const CXCursorKind ik = cg::clang::kind(*it);
                            if (ik == CXCursor_TypeRef
                                || ik == CXCursor_TemplateRef)
                            {
                                continue;
                            }
                            const std::string fn_target =
                                function_target_key(*it);
                            if (!fn_target.empty())
                            {
                                TypeHintRec hint = make_hint(gk, var, loc);
                                hint.type_keys = {fn_target};
                                hint.source = HintSource::AddressOfObject;
                                hint.confidence = Confidence::Medium;
                                hint.fallback_reason = "global_init";
                                emit_hint(std::move(hint));
                            }
                            break;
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
            // def 事件（形态 1）：初始化即函数目标（&f / 裸函数名 /
            // lambda）——局部函数指针槽的直达证据（赋值形态在
            // assignment() 的 fn_target 分支，此处覆盖 `T (*p)() = &f;`
            // 的声明初始化同型）。source 复用 AddressOfObject（取址证据
            // 同族），fallback_reason 区分。
            if (!ctx.fn_key.empty())
            {
                if (const auto init = init_expr_of(c))
                {
                    const std::string fn_target =
                        function_target_key(identity_wrapper_operand(*init));
                    if (!fn_target.empty())
                    {
                        TypeHintRec hint = make_hint(ctx.fn_key, var, loc);
                        hint.type_keys = {fn_target};
                        hint.source = HintSource::AddressOfObject;
                        hint.confidence = Confidence::High;
                        hint.fallback_reason = "fn_seed_init";
                        emit_hint(std::move(hint));
                    }
                }
            }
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
            if (const auto init_raw = init_expr_of(c))
            {
                const CXCursor init = unwrap_expr(*init_raw);
                if (cg::clang::kind(init) == CXCursor_CallExpr)
                {
                    emit_elem_index_read(init, ctx, var, loc);
                }
            }
            // 初始化表达式：最后一个表达式子（跳过类型/属性引用，见
            // init_expr_of）。
            if (const auto init = init_expr_of(c))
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
                    const std::string src = ref_var_name(src_expr);
                    if (!src.empty() && call_result_key(src_expr).empty())
                    {
                        TypeHintRec hint = make_hint(
                            ctx.fn_key,
                            std::string{container_elem_slot_prefix} + var,
                            loc);
                        hint.source = HintSource::ContainerElemFlow;
                        hint.confidence = Confidence::Medium;
                        hint.fallback_reason = "container_elem_flow";
                        hint.related_var = encode_container_elem_slot(src);
                        emit_hint(std::move(hint));
                    }
                }
                hint_from_expr(
                    *init,
                    ctx.fn_key,
                    var,
                    file,
                    static_cast<int>(loc.line),
                    static_cast<int>(loc.column));
            }
        }

        void WalkerCallsite::call_site(const CXCursor& c, const Ctx& ctx)
        {
            const cg::clang::SourceLocation site = cg::clang::location(c);
            const std::string               site_file = norm(site);
            if (!under_roots(site_file, opt))
            {
                return;
            }
            // 构造调用（Constructor 放行）：直接子全是实参，不走下方"首子=
            // 被调用表达式"的形态判定（is_operator_invocation /
            // callee_is_call 在构造上调用的假设不成立）；实参 >=1
            // 才收录，目录不跳过（既有口径：全量收录；call_sites
            // 增量由验收对账观测）。
            if (const CXCursor raw = cg::clang::referenced(c);
                !cg::clang::is_null(raw)
                && cg::clang::kind(raw) == CXCursor_Constructor)
            {
                constructor_call_site(c, raw, ctx, site, site_file);
                return;
            }
            if (is_operator_invocation(c, cg::clang::referenced(c)))
            {
                // 运算符调用本身不是用户间接调用；容器拷贝赋值
                // （dst = src）的元素槽继承在此拦截处理。
                // operator= 上的函数目标写入（std::function 字段
                // `h.fn = &f` 的调用形态 def——裸字段赋值走 assignment()
                // 的 FieldFlow，此处补调用形态，与容器拷贝不互斥）。
                operator_assign_fn_target(c, ctx);
                // 断链 2b：壳槽的 operator= 写侧穿透（p_impl_ = {p} 形）。
                operator_assign_shell_store(c, ctx);
                // 工厂赋值臂：模板特化槽载体被 make_unique/make_shared
                // 赋值（函数体字段工厂赋值，标准库智能指针不满足壳
                // 判据的形态）。
                operator_assign_factory_store(c, ctx);
                container_copy_assign(c, ctx);
                return;
            }
            if (callee_is_call(c))
            {
                // 被调用表达式是内层调用/容器下标：外层调用的是它的结果
                // （函数指针/可调用对象），不得沿用内层被调用者。
                indirect_call(c, ctx, site_file, site);
                return;
            }
            if (is_member_pointer_call(c))
            {
                indirect_call(c, ctx, site_file, site);
                return;
            }
            if (receiver_type_is_dependent(c))
            {
                // 依赖接收者的成员调用：referenced 解析不可信（幻觉边），
                // 具名 calls 边一律不建；receiver 静态类型为空，indirect
                // 降级行对 dispatch 也无候选可解析，一并省去（宁漏勿误）。
                return;
            }
            if (container_write_site(c, ctx))
            {
                // std 容器写集调用（push_back/insert/assign…）：证据已按
                // "#elem:" 槽发行；方法定义在系统头，本就不是用户间接调用。
                return;
            }
            const CXCursor ref = referenced_callable(c);
            if (cg::clang::is_null(ref))
            {
                const CXCursor any_ref = cg::clang::referenced(c);
                if (!cg::clang::is_null(any_ref))
                {
                    const std::string  name = cg::clang::spelling(any_ref);
                    const CXCursorKind raw_kind = cg::clang::kind(any_ref);
                    if (name.starts_with("operator"))
                    {
                        if (name == "operator()")
                        {
                            // 函数对象调用（std::function/lambda/仿函
                            // 数）——operator() 恰是用户间接调用，落
                            // indirect 行（槽锚点在 indirect_call 提取）。
                            // 界外形态（CPO 全局对象/stdexec 定制
                            // 点）叠加 operator() 桥（体采集+实参登记，
                            // 见 cpo_operator_bridge）；界内形态桥内自判
                            // 跳过。
                            cpo_operator_bridge(c, any_ref, ctx);
                            indirect_call(c, ctx, site_file, site);
                        }
                        return; // 其余运算符调用不是用户间接调用
                    }
                    // 构造/析构与被名字过滤掉的内部函数：不是间接调用。
                    if (raw_kind == CXCursor_Constructor
                        || raw_kind == CXCursor_Destructor
                        || raw_kind == CXCursor_ConversionFunction
                        || raw_kind == CXCursor_CXXMethod
                        || raw_kind == CXCursor_FunctionDecl
                        || raw_kind == CXCursor_FunctionTemplate)
                    {
                        return;
                    }
                }
                else if (is_dependent_callee_ref(c))
                {
                    // 未实例化模板里的依赖限定名或依赖成员引用（如 T::f()、
                    // 依赖基类上的 this->f()）：不是间接调用，真实目标交由
                    // 实例体走查按静态边或虚调用点处理。
                    return;
                }
                indirect_call(c, ctx, site_file, site);
                return;
            }
            const std::string ref_file = norm(cg::clang::location(ref));
            // 界外 callee（声明在系统头/未索引 TU）：命中加载系 API 名单才
            // 落站点——这是 dlopen 调用点证据配对的唯一输入源。真实语料的
            // Win32 API 声明在界外（此前此守卫整点丢弃，API 锚点永无输入、
            // dlopen 分支零激活；夹具把声明写在 TU 内掩盖了缺口）。站点照实
            // 落 call_sites，callee 永不解析成库内符号（propagate 侧同名单
            // 短路按名解析，防 API 名撞库内符号），不产生 calls 边；其余界
            // 外调用照旧不收录（量级与语义都不该进库）。
            const bool        external_callee = !under_roots(ref_file, opt);
            const std::string ref_name = cg::clang::spelling(ref);
            // 双名单界外放行：加载系（dlopen 证据配对）与平台回调（注册
            // 契约线索边）。其余界外调用照旧不收录。站点是"契约/证据"不
            // 是调用，callee（API 本身）永不解析。
            const bool loader_site = is_dlopen_api(ref_name);
            const int cb_slot = loader_site ? 0 : callback_param_slot(ref_name);
            // 第三类放行：界外模板实例化（std::sort/thread 类）——站点
            // 落库带 callee_usr（实例桥锚点），实参目标写 external_param_
            // args，与实例体内采集的 invokes 按 (host_usr, param) join。
            // 判定与锚点必须在【原始实例 decl】上做：referenced_callable
            // 会把实例归约回主模板（:1895 的既有语义），而主模板的
            // specialized_template 返回 null，在此判定必假（探针
            // 实证：clang 的 CallExpr referenced 给的就是实例）。
            const CXCursor raw_callee = cg::clang::referenced(c);
            const bool tmpl_instance_site = external_callee && cb_slot == 0 &&
                                            [&]
            {
                if (cg::clang::is_null(raw_callee))
                {
                    return false;
                }
                const CXCursorKind rk = cg::clang::kind(raw_callee);
                // 方法实例（stdexec CPO 的 operator()、算法对象调用）
                // 与函数实例同列；构造实例走 constructor 分支单列。
                if (rk != CXCursor_FunctionDecl && rk != CXCursor_CXXMethod)
                {
                    return false;
                }
                const CXCursor tmpl =
                    cg::clang::specialized_template(raw_callee);
                return !cg::clang::is_null(tmpl) && !is_invalid_cursor(tmpl);
            }();
            if (external_callee && !loader_site && cb_slot == 0
                && !tmpl_instance_site)
            {
                // 函数对象调用（std::function 字段/变量/形参、lambda 闭包
                // 变量）：operator() 定义在界外头，但语义是间接调用点——
                // 首子（implicit object 表达式）经 indirect_call 的
                // MemberRef/DeclRef 分支提取槽锚点（字段名+owner / 变量
                // 名；DeclRef 形参判定顺带覆盖 std::function 形参直传形
                // 态），交消费侧按槽解析。界内仿函数不受影响（external_
                // callee 判定在，走具名路径）。
                if (cg::clang::kind(ref) == CXCursor_CXXMethod
                    && ref_name == "operator()" && has_direct_child(c))
                {
                    indirect_call(c, ctx, site_file, site);
                }
                return;
            }

            CallSiteRec rec;
            rec.caller_key = ctx.fn_key;
            rec.callee = method_ref_of(ref);
            const CXCursorKind ref_kind = cg::clang::kind(ref);
            rec.is_virtual = ref_kind == CXCursor_CXXMethod
                             && cg::clang::is_virtual_method(ref);
            // 限定调用与接收者：被调子式的语法树判据（qualified_callee）及
            // 成员调用第一子 MemberRefExpr 的接收者描述；实参里的命名空间限定
            // 只看被调子式，天然排除。构造调用见 constructor_call_site。
            const std::vector<CXCursor> kids = direct_children(c);
            rec.file = site_file;
            rec.line = static_cast<int>(site.line);
            rec.col = static_cast<int>(site.column);
            if (!kids.empty())
            {
                const CXCursor callee_expr = unwrap_expr(kids.front());
                rec.qualified = qualified_callee(callee_expr);
                apply_member_receiver(rec, callee_expr);
            }
            for (std::size_t i = 1; i < kids.size(); ++i)
            {
                fill_arg_records(
                    rec,
                    c,
                    identity_wrapper_operand(kids[i]),
                    static_cast<int>(i - 1));
            }
            outparam_writeback_call(rec, c, ctx);
            shell_attach_call(rec, c, ref, ctx);
            // 工具写回（f(值, 出参槽)）与 iid 锁（QI(令牌, &out)）的
            // 写回行补采：判据与发射见各函数。
            tool_writeback_call(rec, c, ctx);
            iid_lock_call(rec, c, ctx);
            rec.api_callback = cb_slot > 0;
            if (rec.api_callback)
            {
                callback_reg_of(ctx, kids, cb_slot, site_file, site);
            }
            if (tmpl_instance_site)
            {
                rec.callee_usr = cg::clang::usr(raw_callee);
                // 隐式实例化的函数体不在 TU 顶层遍历（探针定论），从调用
                // 点的实例 decl 直接进入体内采集 invoke。
                external_instance_body(raw_callee, ctx.fn_key);
                // 实参→实例形参的桥（默认参数/实参多于形参时宁漏勿猜：
                // 只对显式给出的实参位直配）。
                int param_count = 0;
                for_each_child(
                    raw_callee,
                    [&](const CXCursor& ch)
                    {
                        if (cg::clang::kind(ch) == CXCursor_ParmDecl)
                        {
                            ++param_count;
                        }
                    });
                for (std::size_t i = 1; i < kids.size(); ++i)
                {
                    const int ordinal = static_cast<int>(i - 1);
                    if (ordinal >= param_count)
                    {
                        break;
                    }
                    const std::string target =
                        function_target_key(identity_wrapper_operand(kids[i]));
                    if (target.empty())
                    {
                        continue;
                    }
                    out.external_param_args.push_back(
                        {.host_usr = rec.callee_usr,
                         .param_index = ordinal,
                         .caller_key = ctx.fn_key,
                         .target_key = target,
                         .file = site_file,
                         .line = rec.line,
                         .col = rec.col});
                }
            }
            if (ctx.fn_key.empty())
            {
                if (!external_callee)
                {
                    emit_non_fn_param_flow(ref, rec, site);
                }
                return;
            }
            emit_normal_call_site(std::move(rec));
        }

        void WalkerCallsite::constructor_call_site(
            const CXCursor&                  c,
            const CXCursor&                  ref,
            const Ctx&                       ctx,
            const cg::clang::SourceLocation& site,
            const std::string&               site_file)
        {
            const std::string ref_file = norm(cg::clang::location(ref));
            if (!under_roots(ref_file, opt))
            {
                // 界外模板构造实例（std::thread t(fn)/std::function`<F>`
                // f=&g 类）：构造体随用户 TU 实例化，体内对形参的调用可见——
                // 与 call_site 的 tmpl_instance_site 同款桥（thread 构造把
                // callable 转发到 _State 存储后由桥函数调用的穿透起点）。
                // 判定：构造的 referenced 是特化实例（specialized 非
                // null）。
                const CXCursor tmpl = cg::clang::specialized_template(ref);
                if (cg::clang::is_null(tmpl) || is_invalid_cursor(tmpl))
                {
                    return;
                }
                // 构造体所在的宿主是类模板实例；体内 invoke 采集用宿主
                // 构造的 USR 作 join 锚（与 external_param_args 对齐）。
                const std::string host_usr = cg::clang::usr(ref);
                if (host_usr.empty())
                {
                    return;
                }
                const std::vector<CXCursor> cargs = ctor_arguments(c, ref);
                std::vector<CXCursor>       fn_args;
                for (const CXCursor& a : cargs)
                {
                    if (!is_type_ref(a))
                    {
                        fn_args.push_back(a);
                    }
                }
                if (fn_args.empty())
                {
                    return;
                }
                // 实参目标桥（只对函数目标实参位直配；与 call_site 同款
                // 宁漏勿猜边界）。
                bool any_target = false;
                for (std::size_t i = 0; i < fn_args.size(); ++i)
                {
                    const std::string target = function_target_key(
                        identity_wrapper_operand(fn_args[i]));
                    if (target.empty())
                    {
                        continue;
                    }
                    any_target = true;
                    out.external_param_args.push_back(
                        {.host_usr = host_usr,
                         .param_index = static_cast<int>(i),
                         .caller_key = ctx.fn_key,
                         .target_key = target,
                         .file = site_file,
                         .line = static_cast<int>(site.line),
                         .col = static_cast<int>(site.column)});
                }
                // 体内采集：构造体是 CXXConstructor（external_instance_body
                // 的 ParmDecl 枚举与 CallExpr 扫描对构造体同样成立）。
                if (any_target)
                {
                    external_instance_body(ref, ctx.fn_key);
                }
                return;
            }
            const std::vector<CXCursor> args = ctor_arguments(c, ref);
            if (args.empty())
            {
                return; // 实参 >=1 门槛（无参构造不收录）
            }
            CallSiteRec rec;
            rec.caller_key = ctx.fn_key;
            rec.callee = method_ref_of(ref);
            rec.is_virtual = false;
            // 限定判定保持 token 判据（第一个 '(' 之前找 "::"）：构造
            // 调用的限定符游标挂在外层 CXXFunctionalCastExpr 的
            // children 上，内层 CXXConstructExpr 不可达（C API 无父
            // 游标链），AST 判据在此面失效；token 判据是唯一覆盖
            // （含 ::T(a) 全局限定——限定符为全局时不产任何子游标，
            // AST 任何判据的盲区）。
            for (const std::string& tok : cg::clang::token_spellings(c))
            {
                if (tok == "(")
                {
                    break;
                }
                if (tok == "::")
                {
                    rec.qualified = true;
                    break;
                }
            }
            rec.file = site_file;
            rec.line = static_cast<int>(site.line);
            rec.col = static_cast<int>(site.column);
            for (std::size_t ai = 0; ai < args.size(); ++ai)
            {
                fill_arg_records(
                    rec,
                    c,
                    identity_wrapper_operand(args[ai]),
                    static_cast<int>(ai));
            }
            out.call_sites.push_back(std::move(rec));
        }

        void WalkerCallsite::tool_writeback_call(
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
            const std::string nm = cg::clang::spelling(raw);
            if (nm.starts_with("operator") || nm.starts_with("__")
                || nm.starts_with("_M_") || nm.starts_with("_X"))
            {
                return;
            }
            const std::vector<CXCursor> params = param_decls_of(raw);
            if (params.empty())
            {
                return;
            }
            const std::vector<CXCursor> kids = direct_children(c);
            if (kids.size() < 3)
            {
                return; // 值与出参两位至少三子（被调表达式 + 两实参）
            }
            for (std::size_t k = 0; k < params.size() && k + 1 < kids.size();
                 ++k)
            {
                const CXCursor out_rec = param_out_direction_record(params[k]);
                if (cg::clang::is_null(out_rec))
                {
                    continue;
                }
                // 出参位实参的槽锚点：fill_arg_records 已按位登记（裸
                // 变量名 / @fld 字段描述符 / 取址方法接收者）。
                if (k >= rec.arg_vars.size() || rec.arg_vars[k].empty())
                {
                    continue;
                }
                const std::string& anchor = rec.arg_vars[k];
                std::string        target_owner = ctx.fn_key;
                std::string        target_var = anchor;
                if (anchor.starts_with(field_slot_prefix))
                {
                    const auto field = decode_field_slot(anchor);
                    if (field.has_value())
                    {
                        target_owner = field->first;
                        target_var = field->second;
                    }
                }
                // 值实参扫描：另位实参的 pointee 记录派生自出参记录。
                for (std::size_t m = 0;
                     m < params.size() && m + 1 < kids.size();
                     ++m)
                {
                    if (m == k)
                    {
                        continue;
                    }
                    const OutValueEvidence ev = outparam_value_evidence(
                        identity_wrapper_operand(kids[m + 1]));
                    if (cg::clang::is_null(ev.record)
                        || is_invalid_cursor(ev.record)
                        || !record_derives_from(ev.record, out_rec))
                    {
                        continue;
                    }
                    const cg::clang::SourceLocation loc =
                        cg::clang::location(c);
                    const std::string file = norm(loc);
                    if (!under_roots(file, opt))
                    {
                        return;
                    }
                    TypeHintRec hint = make_hint(target_owner, target_var, loc);
                    hint.type_keys = ev.keys;
                    hint.source = HintSource::OutParamFlow;
                    hint.confidence = Confidence::Medium;
                    hint.fallback_reason = "out_param_tool";
                    if (ev.keys.empty())
                    {
                        hint.related_var = ev.related_var;
                    }
                    emit_hint(std::move(hint));
                    break; // 一位多值只并一行（槽级并集语义）
                }
            }
        }

        bool WalkerCallsite::container_write_site(
            const CXCursor& c,
            const Ctx&      ctx)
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
            const CXCursor callee_expr = unwrap_expr(kids.front());
            if (cg::clang::kind(callee_expr) != CXCursor_MemberRefExpr)
            {
                return false;
            }
            const std::string callee = cg::clang::spelling(callee_expr);
            if (std::ranges::find(CONTAINER_WRITES, callee)
                == std::end(CONTAINER_WRITES))
            {
                return false;
            }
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
            const std::string owner =
                info.owner_key.empty() ? ctx.fn_key : info.owner_key;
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
                                    const std::string src =
                                        ref_var_name(obj_kids.front());
                                    if (!src.empty())
                                    {
                                        emit_container_elem_flow(
                                            loc,
                                            owner,
                                            slot,
                                            src);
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
                    static_cast<int>(loc.column));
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
                    static_cast<int>(loc.column));
            }
            return true;
        }

        void WalkerCallsite::apply_member_receiver(
            CallSiteRec&    rec,
            const CXCursor& callee_expr)
        {
            if (cg::clang::kind(callee_expr) != CXCursor_MemberRefExpr)
            {
                return;
            }
            const std::vector<CXCursor> member_kids =
                direct_children(callee_expr);
            if (member_kids.empty())
            {
                return;
            }
            const ReceiverInfo info = describe_receiver(member_kids.front());
            rec.receiver_name = info.name;
            rec.receiver_is_this = info.via_this || info.name.empty();
            rec.receiver_owner_key = info.owner_key;
            rec.static_receiver_types = info.static_types;
        }

        void WalkerCallsite::walk_project_template_instances(
            const CXCursor& tu_root)
        {
            const CXCursor            prev_host_fn = host_fn_;
            const cg::util::StringSet no_pre_seen;
            std::string               cur_caller_key;
            cg::clang::walk_template_instances(
                tu_root,
                no_pre_seen,
                [&](std::string_view raw_file) -> bool
                { return under_roots(norm_raw(raw_file), opt); },
                [&](const CXCursor& primary_def) -> bool
                {
                    return under_roots(
                        norm(cg::clang::location(primary_def)),
                        opt);
                },
                [&](const cg::clang::WalkedInstance& inst)
                {
                    out.inst_seen_usrs.push_back(inst.inst_usr);
                    if (inst.truncated)
                    {
                        ++out.inst_bodies_truncated;
                        return;
                    }
                    const std::string primary_file =
                        norm(cg::clang::location(inst.primary_def));
                    cur_caller_key =
                        function_key_of(inst.primary_def, primary_file);
                    host_fn_ = inst.inst_def;
                },
                [&](const cg::clang::WalkedInstance&,
                    const cg::clang::InstanceBodyCall& body_call)
                {
                    collect_instance_virtual_call(
                        body_call.call,
                        cur_caller_key);
                });
            host_fn_ = prev_host_fn;
        }

        void WalkerCallsite::collect_instance_virtual_call(
            const CXCursor&    node,
            const std::string& caller_key)
        {
            const CXCursor raw_callee = cg::clang::referenced(node);
            if (cg::clang::is_null(raw_callee)
                || cg::clang::kind(raw_callee) != CXCursor_CXXMethod
                || !cg::clang::is_virtual_method(raw_callee)
                || cg::clang::is_ignored_callee_name(
                    cg::clang::spelling(raw_callee))
                || cg::clang::is_qualified_call(node))
            {
                return;
            }
            const CXCursor    tgt = cg::clang::primary_template_of(raw_callee);
            const std::string tgt_file = norm(cg::clang::location(tgt));
            const cg::clang::SourceLocation site = cg::clang::location(node);
            const std::string               site_file = norm(site);
            if (!under_roots(tgt_file, opt) || !under_roots(site_file, opt))
            {
                return;
            }
            const CXCursor def = cg::clang::resolve_definition(tgt);
            const CXCursor key_cur = cg::clang::is_null(def) ? tgt : def;
            CallSiteRec    rec;
            rec.caller_key = caller_key;
            rec.callee = method_ref_of(tgt);
            rec.callee_key =
                function_key_of(key_cur, norm(cg::clang::location(key_cur)));
            rec.is_virtual = true;
            rec.file = site_file;
            rec.line = static_cast<int>(site.line);
            rec.col = static_cast<int>(site.column);
            if (const CXCursor first = cg::clang::first_direct_child(node);
                !cg::clang::is_null(first))
            {
                apply_member_receiver(rec, unwrap_expr(first));
            }
            record_project_virtual_site(std::move(rec), node, raw_callee);
        }

    } // namespace collect_detail

} // namespace cg::analysis
