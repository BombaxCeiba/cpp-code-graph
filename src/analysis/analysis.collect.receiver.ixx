/**
 * @module cg.analysis.collect.receiver
 *
 * @brief 走查器继承链的接收者层：接收者描述、工厂存储、运算符桥接、出参
 *        写回证据、间接调用、容器拷贝。类 WalkerReceiver 继承 WalkerDecls。
 */
export module cg.analysis.collect.receiver;

import std;
import cg.util;
import cg.clang.capi.model;
import cg.clang.capi.cursor;
import cg.clang.capi.type;
import cg.analysis.model;
import cg.analysis.collect.common;
import cg.analysis.collect.decls;

export namespace cg::analysis
{

    namespace collect_detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct WalkerReceiver : public WalkerDecls
        {
            using WalkerDecls::WalkerDecls;

            /**
             * @brief `*v.M() = e` 形态的出参壳写回补采（M 命中取址方法判
             *        据，v 命中本函数构造期绑定表）。
             *
             * @internal 工厂体经出参包装壳中转写回（v 以 T** 出参构造、
             *           写侧经 *v.Put() = e 解引用取址方法）此前整层无采
             *           集——写回行落在壳自己的局部上，出参槽（工厂形参）
             *           零行、调用方写回触发永不点火。判据纯结构三闸：
             *           解引用操作数是被调为 CXXMethod 的调用且该方法命中
             *           取址方法判据（所属 pattern 有 operator->、返回
             *           canonical 双剥与 operator-> 单剥同 own 形参拼写）；
             *           接收者是函数域局部（绑定表键域）；接收者名命中
             *           bind_outparam_shell 登记的绑定。命中发 OutParamFlow
             *           行到绑定槽（值证据三通道由 assignment 预计算），
             *           与 v.Set(e) 写回臂同一落点、并集语义。
             */
            void outparam_addressof_writeback(
                const CXCursor&                 operand,
                const std::vector<std::string>& keys,
                const std::string&              related_var,
                const std::string&              related_key,
                const Ctx&                      ctx);

            /** @brief 透传 getter 追源的缓存未命中：记入空游标，交出空的接收者
             *        描述。
             */
            [[nodiscard]]
            auto plain_getter_cache_miss(const std::string& key) -> ReceiverInfo
            {
                plain_getter_cache_.emplace(key, CXCursor{});
                return {};
            }

            /**
             * @brief 断链 4（最小口径）：普通类 getter 的函数体追源。
             *
             * @internal `Get() const { return p_impl_.Get(); }` 形——非模板壳类
             * 的透传链不在 passthrough 表（判据限类模板）。追源边界（宁漏勿
             * 猜）：被调用方法零参、非虚（虚体可能被覆盖，体不代表全部目标）、
             * 定义在本 TU 可见、函数体（递归计，lambda 内 return 计入）恰一条
             * ReturnStmt、return 表达式剥壳后恰是"透传 getter 调用"→ 接收者 =
             * 该 getter 的对象（即壳字段，其槽类型集按 pointee 语义消费）。usr
             * 记忆化防重复体扫描。
             */
            [[nodiscard]]
            auto plain_getter_field_receiver(const CXCursor& call, int depth)
                -> ReceiverInfo;

            /**
             * @brief 抽取调用接收者：剥掉智能指针 `operator->`/`operator*`
             * 包装、 隐式转型与 this->字段。
             *
             * @internal `p->f()` 的接收者是
             * `p`；`sp->f()`（unique_ptr）的接收者 是 `sp`（跳过
             * operator->）；`this->p->f()` 的接收者是字段 `p` 且标记
             * via_this，供字段流按记录所有者查找线索。
             */
            [[nodiscard]]
            auto describe_receiver(CXCursor r, int depth = 0) -> ReceiverInfo;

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
             * @brief 函数体 operator= 的工厂赋值臂：模板特化槽载体被标准
             *        工厂（make_unique/make_shared）赋值时，模板实参即
             *        pointee 证据落槽。
             *
             * @internal 标准库智能指针的存储面（MSVC 经 compressed_pair
             * 嵌套、libc++ 经匿名 struct 展开）不满足指针式壳的直属 T*
             * 字段判据，成员函数体内 `p_ = std::make_unique<T>()` 是
             * operator= 调用形态（裸 BinaryOperator 赋值臂天然不见），
             * 此前整层无采集——函数体字段工厂赋值的类型证据全部落空
             * （夹具 SetUp 形态的成片 fallback）。判据纯结构双闸：LHS
             * 槽载体（字段/局部/形参）静态类型是类模板特化；RHS 被调是
             * make_unique/make_shared 且第 0 模板实参可解为记录。赋值
             * 两端类型兼容由语言保证（工厂返回的同族壳是唯一可赋来源），
             * 槽类型集语义 = pointee（与构造穿透同惯例）。LHS 命中指针
             * 式壳判据时本臂跳过（壳穿透臂已覆盖同形态，避免重复行）；
             * 双闸任一不满足不发（宁漏勿猜）。
             */
            void operator_assign_factory_store(
                const CXCursor& c,
                const Ctx&      ctx);

            /**
             * @brief 界外仿函数/CPO 对象调用桥（推倒重做）。
             *
             * @internal 实测：`my_inc(work)` 的 referenced
             * 直接给 operator() 的实例化特化（带 USR，定义体随 include 可见）
             * ——host 无需构造，此前"记录内按实参数找重载 + referenced=
             * VarDecl 触发"整环绕远且永不命中（仿函数调用形态 referenced 恒为
             * operator() 方法）。界内仿函数（operator() 语义父在根内）走具名
             * 路径（槽/def 事件），此处跳过。实参 = 调用子序列剔除：callee 子
             * （引用==op）、CPO 对象子（引用是 VarDecl 且其类型声明界外）、
             * 类型引用子。
             */
            void cpo_operator_bridge(
                const CXCursor& call,
                const CXCursor& op,
                const Ctx&      ctx);

            /**
             * @brief 落一条间接调用行（函数指针/成员指针/依赖被调用者）。
             *
             * @internal 验收要求这些场景不得静默：没有可解析的家族，也要让
             * call_sites 留下 `indirect_call` 降级原因。
             */
            void indirect_call(
                const CXCursor&                  call,
                const Ctx&                       ctx,
                const std::string&               file,
                const cg::clang::SourceLocation& site)
            {
                CallSiteRec rec;
                rec.caller_key = ctx.fn_key;
                rec.indirect = true;
                rec.is_virtual = false;
                rec.qualified = false;
                rec.file = file;
                rec.line = static_cast<int>(site.line);
                rec.col = static_cast<int>(site.column);
                const std::vector<CXCursor> kids = direct_children(call);
                if (!kids.empty())
                {
                    if (is_unresolved_dependent_operator(call))
                    {
                        return; // 依赖重载运算符按运算符调用处理，不采集
                    }
                    CXCursor       callee = unwrap_expr(kids.front());
                    const CXCursor callee_ref =
                        cg::clang::kind(callee) == CXCursor_DeclRefExpr
                            ? cg::clang::referenced(callee)
                            : CXCursor{};
                    if (cg::clang::kind(callee_ref) == CXCursor_ParmDecl)
                    {
                        // 不求值上下文里的形参调用不是真实调用，不采集调用行。
                        if (is_unevaluated_call(ctx.fn_decl, call))
                        {
                            return;
                        }
                        // operator() 成员调用只接受类模板特化或依赖类型形参；
                        // 具体类对象上的 operator() 重载按运算符调用过滤。
                        if (operator_call_on_concrete_object(call, callee))
                        {
                            return;
                        }
                    }
                    // 件三（逃逸集·读侧）：判据见 escaped_read_anchor。
                    escaped_read_anchor(rec, kids.front());
                    // 容器下标直接调用（形态 3）：判据与发射见
                    // try_container_elem_call；形态命中即发射站点行并返回。
                    if (try_container_elem_call(rec, callee, ctx.fn_key))
                    {
                        return;
                    }
                    // 成员函数指针调用：判据见 resolve_ptr_member_call。
                    resolve_ptr_member_call(rec, callee);
                    // 有名被调（字段/全局函数指针变量）锚点：见
                    // resolve_named_callee。
                    resolve_named_callee(rec, callee);
                    // 被调是本函数形参时的序号：见 resolve_callee_param。
                    resolve_callee_param(rec, callee, ctx.fn_decl);
                }
                out.call_sites.push_back(std::move(rec));
            }

            /**
             * @brief
             * 单个实参的采集层记录：类型集、槽名（含取址槽形态）、返回槽。
             *
             * @internal 取址实参前置：实参是 X.M(...) 且 M 命中取址方法判据
             * （is_addressof_method；成员链比对 Reject
             * 的对抗形态不激活）时，arg_vars 记 接收者 X 的槽名（变量名或 @fld
             * 字段描述符）——该实参的语义是 "X 槽的地址"，交 propagate
             * 的回填触发（callee #p{i} 槽存在 OutParamFlow
             * 行才回填）。取址形态不记返回槽（取址方法的 #ret
             * 不是值来源）也不记类型（取址结果无记录语义）。
             */
            void fill_arg_records(
                CallSiteRec&    rec,
                const CXCursor& call,
                const CXCursor& arg,
                const int       ordinal);

            [[nodiscard]]
            auto outparam_value_evidence(const CXCursor& value)
                -> OutValueEvidence;

            /**
             * @brief 容器拷贝赋值（`dst = src;`）：operator= 是运算符调用，
             *        被 is_operator_invocation 滤出用户调用面——本函数在该滤点
             *        被调用，元素槽继承源元素槽（函数内传播经 "#elem:"
             * 引用拷贝）。
             *
             * @internal CXXOperatorCallExpr 的 libclang 形态是 CallExpr 直接子
             * [operator 引用, 接收者, 实参]；成员调用形态首子是 MemberRefExpr
             * （接收者取其对象子）。仅同域变量/字段源（返回容器不走元素流，
             * 返回槽类型是容器对象而非元素）。声明期闸门在先，未登记 no-op。
             */
            void container_copy_assign(const CXCursor& c, const Ctx& ctx);
        };

        void WalkerReceiver::outparam_addressof_writeback(
            const CXCursor&                 operand,
            const std::vector<std::string>& keys,
            const std::string&              related_var,
            const std::string&              related_key,
            const Ctx&                      ctx)
        {
            if (outparam_bindings_.empty() || ctx.fn_key.empty())
            {
                return;
            }
            if (cg::clang::kind(operand) != CXCursor_CallExpr)
            {
                return;
            }
            const CXCursor m = cg::clang::referenced(operand);
            if (cg::clang::is_null(m)
                || cg::clang::kind(m) != CXCursor_CXXMethod)
            {
                return;
            }
            const auto hit = addressof_method(m);
            if (!hit.has_value() || hit->chain == AddressofChain::Reject)
            {
                return;
            }
            const std::vector<CXCursor> kids = direct_children(operand);
            if (kids.empty())
            {
                return;
            }
            const CXCursor callee_expr = unwrap_expr(kids.front());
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
            const ReceiverInfo ri = describe_receiver(member_kids.front());
            if (ri.name.empty() || ri.name == "this" || !ri.owner_key.empty())
            {
                return; // 绑定表是函数域局部形态；字段/隐式 this 不采
            }
            const auto it = outparam_bindings_.find(
                cg::util::compose_key(ctx.fn_key, ri.name));
            if (it == outparam_bindings_.end())
            {
                return;
            }
            const cg::clang::SourceLocation loc = cg::clang::location(operand);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt))
            {
                return;
            }
            TypeHintRec hint =
                make_hint(it->second.owner_key, it->second.var_name, loc);
            hint.type_keys = keys;
            hint.source = HintSource::OutParamFlow;
            hint.confidence = Confidence::Medium;
            hint.fallback_reason = "out_param_flow";
            if (keys.empty())
            {
                hint.related_var = related_var;
                hint.related_key = related_key;
            }
            emit_hint(std::move(hint));
        }

        auto WalkerReceiver::plain_getter_field_receiver(
            const CXCursor& call,
            int             depth) -> ReceiverInfo
        {
            if (depth >= 4)
            {
                return {};
            }
            const CXCursor ref = cg::clang::referenced(call);
            if (cg::clang::is_null(ref)
                || cg::clang::kind(ref) != CXCursor_CXXMethod
                || cg::clang::is_virtual_method(ref)
                || cg::clang::is_static_method(ref))
            {
                return {};
            }
            bool has_parm = false;
            for_each_child(
                ref,
                [&](const CXCursor& ch)
                {
                    if (cg::clang::kind(ch) == CXCursor_ParmDecl)
                    {
                        has_parm = true;
                    }
                });
            if (has_parm)
            {
                return {}; // getter 不带参
            }
            const std::string key = cg::clang::usr(ref);
            if (key.empty())
            {
                return {};
            }
            const auto it = plain_getter_cache_.find(key);
            if (it != plain_getter_cache_.end())
            {
                return cg::clang::is_null(it->second)
                           ? ReceiverInfo{}
                           : describe_receiver(it->second, depth + 1);
            }
            const CXCursor def = cg::clang::definition_of(ref);
            if (cg::clang::is_null(def) || is_invalid_cursor(def))
            {
                return plain_getter_cache_miss(key);
            }
            CXCursor value{};
            int      returns = 0;
            if (!sole_return_value(def, &value, &returns))
            {
                return plain_getter_cache_miss(key);
            }
            const CXCursor obj =
                passthrough_getter_object(unwrap_expr(strip_casts(value)));
            if (cg::clang::is_null(obj))
            {
                return plain_getter_cache_miss(key);
            }
            plain_getter_cache_.emplace(key, obj);
            return describe_receiver(obj, depth + 1);
        }

        auto WalkerReceiver::describe_receiver(CXCursor r, int depth)
            -> ReceiverInfo
        {
            ReceiverInfo info;
            r = unwrap_expr(r);
            switch (cg::clang::kind(r))
            {
            case CXCursor_DeclRefExpr:
            {
                const CXCursor var = cg::clang::referenced(r);
                if (cg::clang::is_null(var))
                {
                    return info;
                }
                const bool cross_body = cross_fn_body_decl(var);
                info.name =
                    cross_body ? std::string{} : cg::clang::spelling(var);
                const std::string key =
                    record_key_of_decl(cg::clang::type_declaration(var));
                if (!key.empty())
                {
                    info.static_types.push_back(key);
                }
                // 声明类型是透传壳类模板实例时追加 pointee 实参记录 key
                // （壳自身的 key 保留：界外壳 key 为空、实参界内时静态类型
                // 由实参独自承载）。判据零名字（结构判定），标准库/自定义壳
                // 同享；无可剥实参时行为与剥壳前一致。
                const std::string pointee = shell_pointee_key(var);
                if (!pointee.empty())
                {
                    info.static_types.push_back(pointee);
                }
                return info;
            }
            case CXCursor_CXXThisExpr:
            {
                info.name = "this";
                const std::string key =
                    record_key_of_decl(cg::clang::type_declaration(r));
                if (!key.empty())
                {
                    info.static_types.push_back(key);
                    info.owner_key = key;
                }
                return info;
            }
            case CXCursor_UnaryOperator:
            {
                // 出参解引用（`(*pp_out)->AddRef()`）：接收者 = 解引用
                // 下的槽（写入 *pp_out 的对象即该槽的内容，槽类型集
                // 按出参写回臂的 pointee 语义与接收者动态面天然对
                // 齐）。token 首符 "*" 才是解引用（++/--/取址等其它一
                // 元形态不碰）；结果整体透传内层（pp_out 的名字、字
                // 段域与 via_this 原样），静态面不新产——操作数是双
                // 指针槽，无 record 声明可取，与一级指针接收者
                // （`p->f()` 的 DeclRefExpr 分支）同口径留空。
                const std::vector<std::string> toks =
                    cg::clang::token_spellings(r);
                if (toks.empty() || toks.front() != "*" || depth >= 4)
                {
                    return info;
                }
                const std::vector<CXCursor> kids = direct_children(r);
                if (kids.empty())
                {
                    return info;
                }
                const ReceiverInfo inner =
                    describe_receiver(kids.front(), depth + 1);
                if (inner.name.empty() || inner.name == "this")
                {
                    return info;
                }
                return inner;
            }
            case CXCursor_ArraySubscriptExpr:
            {
                // 容器元素下标（`items_[i]->AddRef()`）：接收者 = 容器
                // 的元素，槽名 = 元素槽前缀 + 容器名（与声明期
                // register_container_elem / 写回臂 elem_index_write 的
                // 槽命名同源对齐，find_slot 按名直配元素槽）。owner 域
                // 与 via_this 透传容器基表达式（字段容器归声明记录，
                // 局部容器归函数域）；静态面不新产（元素声明类型经元
                // 素槽的 Declared 行进入声明面回退，表达式的元素类型
                // 多为指针，无 record 声明可取）。
                if (depth >= 4)
                {
                    return info;
                }
                const std::vector<CXCursor> kids = direct_children(r);
                if (kids.empty())
                {
                    return info;
                }
                const ReceiverInfo base =
                    describe_receiver(kids.front(), depth + 1);
                if (base.name.empty() || base.name == "this"
                    || base.name.starts_with(container_elem_slot_prefix))
                {
                    return info;
                }
                info.name = std::string{container_elem_slot_prefix} + base.name;
                info.via_this = base.via_this;
                info.owner_key = base.owner_key;
                return info;
            }
            case CXCursor_MemberRefExpr:
            {
                // this->p / obj.p：值语义的接收者是字段本身。
                const std::vector<CXCursor> kids = direct_children(r);
                info.name = cg::clang::spelling(r);
                // 本 libclang 对隐式 this 成员访问不暴露基表达式（无子）；
                // 只有显式对象访问才有子。无子 => this->field。
                if (kids.empty())
                {
                    info.via_this = true;
                }
                else
                {
                    const ReceiverInfo object = describe_receiver(kids.front());
                    info.via_this = object.name == "this" || object.via_this;
                }
                // 字段槽的所属记录来自 FieldDecl 的语义父，显式对象访问
                // （obj.field）也能据此找到槽。
                const CXCursor field = cg::clang::referenced(r);
                if (!cg::clang::is_null(field))
                {
                    info.owner_key =
                        record_key_of_decl(cg::clang::semantic_parent(field));
                }
                const std::string key =
                    record_key_of_decl(cg::clang::type_declaration(r));
                if (!key.empty())
                {
                    info.static_types.push_back(key);
                }
                // 字段类型是透传壳时同款追加 pointee 实参（隐式 this 字段
                // 与显式对象字段的静态面同源，剥壳判据与变量分支一致）。
                const std::string pointee = shell_pointee_key(r);
                if (!pointee.empty())
                {
                    info.static_types.push_back(pointee);
                }
                return info;
            }
            case CXCursor_CallExpr:
            {
                const CXCursor    ref = cg::clang::referenced(r);
                const std::string callee = cg::clang::is_null(ref)
                                               ? std::string{}
                                               : cg::clang::spelling(ref);
                // 容器下标（`items_[i]->AddRef()`）：接收者语义是容器
                // 的元素不是容器本身（容器槽类型集是容器对象），槽名
                // 包元素前缀（与声明期 register_container_elem / 写回
                // 臂 elem_index_write 的槽命名对齐，find_slot 按名直配
                // 元素槽）。静态面不新产：元素声明类型经元素槽的
                // Declared 行进入声明面回退。
                const bool elem_index = callee == "operator[]";
                if (callee == "operator->" || callee == "operator*"
                    || elem_index)
                {
                    // libclang 的 CXXOperatorCallExpr 子顺序与 AST dump
                    // 不同：
                    // 对象表达式在前、运算符函数引用在后；跳过函数引用，
                    // 取第一个真正描述对象/变量的子表达式。
                    bool resolved = false;
                    for_each_child(
                        r,
                        [&](const CXCursor& kid)
                        {
                            if (resolved)
                            {
                                return; // 已取得接收者（找到即停）
                            }
                            const CXCursor unwrapped_kid = unwrap_expr(kid);
                            const CXCursor kid_ref =
                                cg::clang::referenced(unwrapped_kid);
                            if (!cg::clang::is_null(kid_ref)
                                && cg::clang::spelling(kid_ref).starts_with(
                                    "operator"))
                            {
                                return;
                            }
                            if (cg::clang::kind(unwrapped_kid)
                                    == CXCursor_DeclRefExpr
                                && !cg::clang::is_null(kid_ref)
                                && (cg::clang::kind(kid_ref)
                                        == CXCursor_CXXMethod
                                    || cg::clang::kind(kid_ref)
                                           == CXCursor_FunctionDecl
                                    || cg::clang::kind(kid_ref)
                                           == CXCursor_FunctionTemplate))
                            {
                                return; // 运算符函数引用
                            }
                            ReceiverInfo object =
                                describe_receiver(kid, depth + 1);
                            if (!object.name.empty())
                            {
                                info = object;
                                resolved = true;
                            }
                        });
                    if (elem_index && resolved && info.name != "this"
                        && !info.name.starts_with(container_elem_slot_prefix))
                    {
                        info.name =
                            std::string{container_elem_slot_prefix} + info.name;
                    }
                    return info;
                }
                // 断链 1/3：透传 getter 链式接收者（p.Get()->Virt()）——
                // getter 返回 own 模板形参，值即壳实例槽的 pointee，接收者
                // 语义 = 壳实例（其槽类型集按构造穿透惯例即 pointee
                // 集）。解到 对象表达式递归解读。
                if (depth < 4 && !cg::clang::is_null(ref)
                    && cg::clang::kind(ref) == CXCursor_CXXMethod)
                {
                    const CXCursor obj = passthrough_getter_object(r);
                    if (!cg::clang::is_null(obj))
                    {
                        const ReceiverInfo inner =
                            describe_receiver(obj, depth + 1);
                        if (!inner.name.empty() && inner.name != "this")
                        {
                            return inner;
                        }
                        return info;
                    }
                    // 断链 4（最小口径）：非模板壳透传链——函数体恰一条
                    // return 且 return 的是壳字段上的透传 getter 调用时，接
                    // 收者 = 该壳字段（plain_getter_field_receiver 内含全部
                    // 边界）。
                    const ReceiverInfo chased =
                        plain_getter_field_receiver(r, depth);
                    if (!chased.name.empty() && chased.name != "this")
                    {
                        return chased;
                    }
                    // 断链 5：静态方法壳工厂链式接收者（`类::Attach(p)->
                    // Virt()`）——工厂返回壳、T* 位实参才是 pointee 载体，
                    // 链式接收者语义 = 工厂 T* 位实参的接收者（与透传
                    // getter 方向相反：getter 是 壳.方法() 返回 T*，工厂是
                    // 类::方法(T*) 返回壳）。
                    const CXCursor factory_arg =
                        shell_factory_pointee_argument(r, ref);
                    if (!cg::clang::is_null(factory_arg))
                    {
                        const ReceiverInfo inner =
                            describe_receiver(factory_arg, depth + 1);
                        if (!inner.name.empty() && inner.name != "this")
                        {
                            return inner;
                        }
                        return info;
                    }
                }
                return info;
            }
            default:
                return info;
            }
        }

        void WalkerReceiver::apply_member_receiver(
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

        void WalkerReceiver::operator_assign_factory_store(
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
            if (lk != CXCursor_MemberRefExpr && lk != CXCursor_DeclRefExpr)
            {
                return;
            }
            if (typed_pointer_shell(lhs))
            {
                return; // 壳穿透臂已覆盖，避免重复行
            }
            const CXCursor inst = cg::clang::type_declaration(lhs);
            if (cg::clang::is_null(inst) || is_invalid_cursor(inst))
            {
                return;
            }
            const CXCursor pattern = cg::clang::specialized_template(inst);
            if (cg::clang::is_null(pattern) || is_invalid_cursor(pattern)
                || cg::clang::kind(pattern) != CXCursor_ClassTemplate)
            {
                return;
            }
            const CXCursor rhs = unwrap_expr(kids.back());
            const CXCursor callee = referenced_callable(rhs);
            if (cg::clang::is_null(callee)
                || cg::clang::kind(callee) == CXCursor_Constructor)
            {
                return;
            }
            const std::string factory = cg::clang::spelling(callee);
            if (factory != "make_unique" && factory != "make_shared")
            {
                return;
            }
            const CXCursor arg0 =
                cg::clang::type_template_arg_declaration(rhs, 0);
            const std::string key = record_key_of_decl(arg0);
            if (key.empty())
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
            TypeHintRec hint = make_hint(dest.owner_key, dest.var_name, loc);
            hint.type_keys.assign(1, key);
            hint.source = factory == "make_unique" ? HintSource::MakeUnique
                                                   : HintSource::MakeShared;
            hint.confidence = Confidence::Medium;
            hint.fallback_reason = std::string{source_name(hint.source)};
            emit_hint(std::move(hint));
        }

        void WalkerReceiver::cpo_operator_bridge(
            const CXCursor& call,
            const CXCursor& op,
            const Ctx&      ctx)
        {
            const CXCursor rec = cg::clang::semantic_parent(op);
            if (cg::clang::is_null(rec)
                || !cg::clang::is_record_kind(cg::clang::kind(rec)))
            {
                return;
            }
            const std::string rec_file = norm(cg::clang::location(rec));
            if (under_roots(rec_file, opt))
            {
                return; // 界内仿函数：具名路径（槽/def 事件）处理
            }
            const std::string host_usr = cg::clang::usr(op);
            if (host_usr.empty())
            {
                return;
            }
            external_instance_body(op, ctx.fn_key);
            const cg::clang::SourceLocation site = cg::clang::location(call);
            const std::string               site_file = norm(site);
            int                             idx = 0;
            bool                            receiver_seen = false;
            for_each_child(
                call,
                [&](const CXCursor& kid)
                {
                    if (is_type_ref(kid))
                    {
                        return;
                    }
                    const CXCursor r = cg::clang::referenced(unwrap_expr(kid));
                    if (!cg::clang::is_null(r)
                        && cg::clang::equal_cursors(r, op))
                    {
                        return; // callee 子（operator() 声明引用）
                    }
                    if (!receiver_seen)
                    {
                        // 首个非 callee 子是接收者位（CXXOperatorCallExpr
                        // 的 隐式对象表达式）：CPO 对象本身（或
                        // this）——不计
                        // 实参。实测（stdexec 语料）：stdexec::then 的
                        // begin 实参也是界外类型变量，不能按"类型界外"泛化
                        // 跳过，只跳位置。
                        receiver_seen = true;
                        return;
                    }
                    const std::string target =
                        function_target_key(unwrap_expr(kid), true);
                    if (!target.empty())
                    {
                        out.external_param_args.push_back(
                            {.host_usr = host_usr,
                             .param_index = idx,
                             .caller_key = ctx.fn_key,
                             .target_key = target,
                             .file = site_file,
                             .line = static_cast<int>(site.line),
                             .col = static_cast<int>(site.column)});
                    }
                    ++idx;
                });
        }

        void WalkerReceiver::fill_arg_records(
            CallSiteRec&    rec,
            const CXCursor& call,
            const CXCursor& arg,
            const int       ordinal)
        {
            const CXCursor arg_core = strip_casts(arg);
            CXCursor       anchor_expr = arg_core;
            if (is_callable_type(arg_core))
            {
                anchor_expr =
                    peel_transparent_wrappers(arg_core, true, false, 6);
            }
            if (cg::clang::kind(arg_core) == CXCursor_CallExpr)
            {
                const CXCursor m = cg::clang::referenced(arg_core);
                if (!cg::clang::is_null(m)
                    && cg::clang::kind(m) == CXCursor_CXXMethod
                    && cg::clang::canonical_result_pointee_spelling(m, 2)
                           .has_value())
                { // 前置廉价闸（结果能剥两层指针）
                    const auto hit = addressof_method(m);
                    if (hit.has_value() && hit->chain != AddressofChain::Reject)
                    {
                        const std::vector<CXCursor> kids =
                            direct_children(arg_core);
                        if (!kids.empty())
                        {
                            const CXCursor callee_expr =
                                unwrap_expr(kids.front());
                            if (cg::clang::kind(callee_expr)
                                == CXCursor_MemberRefExpr)
                            {
                                const std::vector<CXCursor> member_kids =
                                    direct_children(callee_expr);
                                if (!member_kids.empty())
                                {
                                    const ReceiverInfo info =
                                        describe_receiver(member_kids.front());
                                    if (!info.name.empty()
                                        && info.name != "this")
                                    {
                                        push_slot_anchor(
                                            rec,
                                            info.name,
                                            info.owner_key);
                                        return;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            // 断链 1（实参侧）：透传 getter 调用实参（sink(p.Get()) /
            // Equals(rhs.Get())）——实参值 = getter 接收者壳实例槽的
            // pointee 集，arg_vars 记接收者槽（变量名或 @fld 描述符），不
            // 记 @fn 返回槽（pattern #ret 恒空）也不记静态类型。
            if (cg::clang::kind(arg_core) == CXCursor_CallExpr)
            {
                const CXCursor obj = passthrough_getter_object(arg_core);
                if (!cg::clang::is_null(obj))
                {
                    const ReceiverInfo info = describe_receiver(obj);
                    if (!info.name.empty() && info.name != "this")
                    {
                        push_slot_anchor(rec, info.name, info.owner_key);
                        return;
                    }
                }
            }
            // 容器元素实参（v[i] / m[k]）：槽锚点为 "#elem:<容器>"，槽属主
            // 按字段记录域 / 全局变量域 / 调用函数域解析；未登记元素槽
            // 不记锚点（与声明期闸门同源）。
            {
                const FlowDestination dest =
                    flow_destination_of(anchor_expr, rec.caller_key);
                if (dest.is_elem)
                {
                    push_slot_anchor(
                        rec,
                        dest.var_name,
                        dest.owner_key == rec.caller_key ? std::string{}
                                                         : dest.owner_key);
                    return;
                }
            }
            // 断链（handler-flow 解引用穿透）：解引用实参穿透记名——`*p`（p
            // 指向 record 的 一级指针）作直接调用第 ordinal 实参，且 callee
            // 第 ordinal 形 参是 record
            // 引用/指针（值形参=切片，闸死）时，arg_vars 记操作
            // 数槽名（变量裸名 / @fld 字段描述符）。lambda 捕获引用解析回外
            // 层形参、按首版语义归调用点所在函数域；其余通道留空——该实参
            // 的证据只能沿槽传播，不产生直接类型（与透传 getter 分支同型的
            // "只记锚点"约定）。callee 无 ParmDecl（间接调用/模板实例）或任
            // 一判据不过时维持现状空名（宁漏勿猜）。
            if (cg::clang::kind(arg_core) == CXCursor_UnaryOperator)
            {
                const std::vector<std::string> toks =
                    cg::clang::token_spellings(arg_core);
                if (!toks.empty() && toks.front() == "*"
                    && callee_param_takes_record_ref_or_ptr(call, ordinal))
                {
                    const auto slot = slot_ref_of(arg, true);
                    if (slot.has_value() && !slot->var_name.empty())
                    {
                        push_slot_anchor(rec, slot->var_name, slot->owner_key);
                        return;
                    }
                }
            }
            rec.arg_types.push_back(expr_type_keys(arg));
            std::string arg_var =
                flow_value_of(anchor_expr, rec.caller_key, rec.caller_key)
                    .related_var;
            rec.arg_vars.push_back(std::move(arg_var));
            rec.arg_call_keys.push_back(call_result_key(arg));
            std::string target_key;
            // 平台接口 = 被调声明在界外且名字在平台名单里；项目内的同名函数
            // 不是平台接口，其实参走下面的普通取键路径。被调名字取调用点记
            // 录里的 callee（与被调声明同一份拼写），不在每个实参上重取。
            const int platform_slot =
                platform_callback_slot(rec.callee.name, rec.callee_external);
            if (platform_slot > 0 && ordinal == platform_slot - 1)
            {
                // 平台回调位先剥外层显式转型与单子一元运算符，再交共用取键：
                // 与运行时平台回调边发射共用同一目标键口径。
                if (cg::clang::kind(arg_core) == CXCursor_UnaryOperator)
                {
                    const std::vector<CXCursor> sub = direct_children(arg_core);
                    target_key =
                        sub.size() == 1
                            ? function_target_key(strip_casts(sub.front()))
                            : std::string{};
                }
                else
                {
                    target_key = function_target_key(arg_core);
                }
            }
            else
            {
                target_key = function_target_key(arg);
            }
            rec.arg_targets.push_back(std::move(target_key));
        }

        auto WalkerReceiver::outparam_value_evidence(const CXCursor& value)
            -> OutValueEvidence
        {
            OutValueEvidence   evidence;
            const CXCursor     core = unwrap_expr(strip_casts(value));
            const CXCursorKind k = cg::clang::kind(core);
            if (k == CXCursor_CallExpr)
            {
                if (typed_pointer_shell(core))
                {
                    const CXCursor pattern = cg::clang::specialized_template(
                        cg::clang::type_declaration(core));
                    const auto tp = shell_tp_field_slot(pattern);
                    if (!tp.has_value())
                    {
                        return evidence;
                    }
                    const CXCursor arg =
                        cg::clang::type_template_arg_declaration(
                            core,
                            tp->tp_index);
                    if (cg::clang::is_null(arg) || is_invalid_cursor(arg)
                        || !cg::clang::is_record_kind(cg::clang::kind(arg)))
                    {
                        return evidence;
                    }
                    evidence.keys.push_back(record_key_of_decl(arg));
                    evidence.record = arg;
                    return evidence;
                }
                const CXCursor obj = passthrough_getter_object(core);
                if (!cg::clang::is_null(obj))
                {
                    const ReceiverInfo ri = describe_receiver(obj);
                    if (!ri.name.empty() && ri.name != "this")
                    {
                        const auto idx = passthrough_pointee_index(obj);
                        if (idx.has_value())
                        {
                            const CXCursor arg =
                                cg::clang::type_template_arg_declaration(
                                    obj,
                                    *idx);
                            if (!cg::clang::is_null(arg)
                                && !is_invalid_cursor(arg)
                                && cg::clang::is_record_kind(
                                    cg::clang::kind(arg)))
                            {
                                evidence.related_var = ri.owner_key.empty()
                                                           ? ri.name
                                                           : encode_field_slot(
                                                                 ri.owner_key,
                                                                 ri.name);
                                evidence.record = arg;
                            }
                        }
                    }
                }
                return evidence;
            }
            if (k == CXCursor_CXXNewExpr)
            {
                evidence.keys = expr_type_keys(core);
                evidence.record = cg::clang::pointee_declaration(core);
                return evidence;
            }
            if (k == CXCursor_DeclRefExpr || k == CXCursor_MemberRefExpr)
            {
                const CXCursor decl = cg::clang::referenced(core);
                if (cg::clang::is_null(decl))
                {
                    return evidence;
                }
                const CXCursorKind dk = cg::clang::kind(decl);
                if ((dk != CXCursor_VarDecl && dk != CXCursor_ParmDecl
                     && dk != CXCursor_FieldDecl)
                    || !cg::clang::is_pointer_or_reference(decl))
                {
                    return evidence;
                }
                const CXCursor rec = cg::clang::pointee_declaration(decl);
                if (cg::clang::is_null(rec) || is_invalid_cursor(rec)
                    || !cg::clang::is_record_kind(cg::clang::kind(rec)))
                {
                    return evidence;
                }
                evidence.related_var = ref_var_name(core);
                evidence.record = rec;
                return evidence;
            }
            return evidence;
        }

        void WalkerReceiver::container_copy_assign(
            const CXCursor& c,
            const Ctx&      ctx)
        {
            if (ctx.fn_key.empty())
            {
                return;
            }
            const CXCursor m = cg::clang::referenced(c);
            if (cg::clang::is_null(m)
                || cg::clang::kind(m) != CXCursor_CXXMethod
                || cg::clang::spelling(m) != "operator=")
            {
                return;
            }
            const std::vector<CXCursor> kids = direct_children(c);
            if (kids.size() < 2)
            {
                return;
            }
            // 子游标按源码位置排序（libclang 契约）：`dst = src` 的 callee
            // 引用（operator=，位于 '=' 处）可能夹在接收者与实参之间——
            // 按内容识别而非位置：排除引用 operator= 的子游标，其余恰两
            // 个依源位置为接收者与实参。
            std::vector<CXCursor> operands;
            for (const CXCursor& kid : kids)
            {
                const CXCursor     inner = unwrap_expr(kid);
                const CXCursorKind ik = cg::clang::kind(inner);
                if (ik == CXCursor_DeclRefExpr || ik == CXCursor_MemberRefExpr)
                {
                    const CXCursor r = cg::clang::referenced(inner);
                    if (!cg::clang::is_null(r)
                        && (cg::clang::kind(r) == CXCursor_CXXMethod
                            || cg::clang::kind(r) == CXCursor_FunctionTemplate)
                        && cg::clang::spelling(r) == "operator=")
                    {
                        continue; // callee 引用，不是操作数
                    }
                }
                operands.push_back(inner);
            }
            if (operands.size() != 2)
            {
                return;
            }
            const CXCursor        lhs = operands.front();
            const CXCursor        rhs = operands.back();
            const FlowDestination dest = flow_destination_of(lhs, ctx.fn_key);
            if (dest.is_elem || dest.owner_key.empty() || dest.var_name.empty())
            {
                return;
            }
            const std::string& owner = dest.owner_key;
            const std::string& recv = dest.var_name;
            if (!elem_slot_registered(owner, recv))
            {
                return;
            }
            const FlowValue flow = flow_value_of(rhs, owner, ctx.fn_key);
            if (flow.related_var.empty() || !flow.related_key.empty())
            {
                return; // 初始化列表/返回容器等：无元素流形态
            }
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt))
            {
                return;
            }
            emit_container_elem_flow(
                loc,
                owner,
                std::string{container_elem_slot_prefix} + recv,
                flow.related_var);
        }

    } // namespace collect_detail

} // namespace cg::analysis
