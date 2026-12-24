/**
 * @module cg.analysis.collect.callsite
 *
 * @brief 走查器继承链的调用点层：调用表达式分类、构造调用与工具写回的
 *        调用点采集。类 WalkerCallsite 继承 WalkerFlow。
 */
export module cg.analysis.collect.callsite;

import std;
import cg.clang.capi.model;
import cg.clang.capi.cursor;
import cg.analysis.model;
import cg.analysis.collect.common;
import cg.analysis.collect.flow;

export namespace cg::analysis
{

    namespace collect_detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct WalkerCallsite : public WalkerFlow
        {
            using WalkerFlow::WalkerFlow;

            /**
             * @brief 被调声明是否是界外模板实例（函数实例或方法实例）。
             *
             * @internal 只在原始被调声明上判定：referenced_callable 会把
             *           实例归约回主模板，而主模板的 specialized_template
             *           为空，按归约后的游标判定会漏掉实例站点。构造实例走
             *           constructor_call_site 的分支，不在此列。
             */
            [[nodiscard]]
            static auto is_external_template_instance(const CXCursor& callee)
                -> bool;

            void call_site(const CXCursor& c, const Ctx& ctx);

            /**
             * @brief 构造调用点（实参 >=1；无接收者、恒非虚）。
             *
             * @internal callee 用 Constructor 引用自身（method_ref_of 的
             * sig_hash 来自其形参拼写）；解析后的可调用种类判定
             * （cg::db::is_callable）含 Constructor，全局实参->形参传播与出参
             * 回填（callee 写 *pp 的构造注入 形态）天然可用。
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
        };

        auto WalkerCallsite::is_external_template_instance(
            const CXCursor& callee) -> bool
        {
            if (cg::clang::is_null(callee))
            {
                return false;
            }
            const CXCursorKind rk = cg::clang::kind(callee);
            if (rk != CXCursor_FunctionDecl && rk != CXCursor_CXXMethod)
            {
                return false;
            }
            const CXCursor tmpl = cg::clang::specialized_template(callee);
            return !cg::clang::is_null(tmpl) && !is_invalid_cursor(tmpl);
        }

        void WalkerCallsite::call_site(const CXCursor& c, const Ctx& ctx)
        {
            const cg::clang::SourceLocation site = cg::clang::location(c);
            const std::string               site_file = norm(site);
            if (!under_roots(site_file, opt))
            {
                return;
            }
            record_call_evidence(c);
            const CXCursor raw_callee = cg::clang::referenced(c);
            // 构造调用（Constructor 放行）：直接子全是实参，不走下方"首子=
            // 被调用表达式"的形态判定（is_operator_invocation /
            // callee_is_call 在构造上调用的假设不成立）；实参 >=1
            // 才收录，目录不跳过（既有口径：全量收录；call_sites
            // 增量由验收对账观测）。
            if (!cg::clang::is_null(raw_callee)
                && cg::clang::kind(raw_callee) == CXCursor_Constructor)
            {
                constructor_call_site(c, raw_callee, ctx, site, site_file);
                return;
            }
            if (is_operator_invocation(c, raw_callee))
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
                if (!cg::clang::is_null(raw_callee))
                {
                    const std::string  name = cg::clang::spelling(raw_callee);
                    const CXCursorKind raw_kind = cg::clang::kind(raw_callee);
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
                            cpo_operator_bridge(c, raw_callee, ctx);
                            indirect_call(c, ctx, site_file, site);
                        }
                        return; // 其余运算符调用不是用户间接调用
                    }
                    // 构造已在入口分流；析构与被名字过滤掉的内部函数不是
                    // 间接调用。
                    if (raw_kind == CXCursor_Destructor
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
                    // 未实例化模板里的依赖限定名、依赖成员引用（如 T::f()、
                    // 依赖基类上的 this->f()）或指向重载集的名字引用：不是
                    // 间接调用，真实目标交由实例体走查按静态边或虚调用点
                    // 处理。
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
            // 被调声明在不在界外这一事实随调用点记录落库（callee_external）：
            // 平台接口的认定是"名字在平台名单里且声明在界外"，项目内自己写
            // 的同名函数声明在界内，照常解析成库内符号并走行为归纳。
            const bool        external_callee = !under_roots(ref_file, opt);
            const std::string ref_name = cg::clang::spelling(ref);
            // 双名单界外放行：加载系（dlopen 证据配对）与平台回调（回调
            // 注册边候选站点）。其余界外调用照旧不收录。站点是"契约/证据"
            // 不是调用，callee（API 本身）永不解析。
            const bool loader_site = is_dlopen_api(ref_name);
            const int cb_slot = loader_site ? 0 : callback_param_slot(ref_name);
            // 第三类放行：界外模板实例化（std::sort/thread 类）——站点
            // 落库带 callee_usr（实例桥锚点），实参目标写 external_param_
            // args，与实例体内采集的 invokes 按 (host_usr, param) join。
            // 判定与锚点必须在【原始实例 decl】上做：referenced_callable
            // 会把实例归约回主模板（:1895 的既有语义），而主模板的
            // specialized_template 返回 null，在此判定必假（探针
            // 实证：clang 的 CallExpr referenced 给的就是实例）。
            const bool tmpl_instance_site =
                external_callee && cb_slot == 0
                && is_external_template_instance(raw_callee);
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
            rec.callee_external = external_callee;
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
            if (tmpl_instance_site)
            {
                rec.callee_usr = cg::clang::usr(raw_callee);
                // 隐式实例化的函数体不在 TU 顶层遍历（探针定论），从调用
                // 点的实例 decl 直接进入体内采集 invoke。
                external_instance_body(raw_callee, ctx.fn_key);
                // 实参→实例形参的桥（默认参数/实参多于形参时宁漏勿猜：
                // 只对显式给出的实参位直配）。
                std::span<const CXCursor> args = kids;
                if (!args.empty())
                {
                    args = args.subspan(1);
                }
                const std::size_t param_count =
                    param_decls_of(raw_callee).size();
                if (args.size() > param_count)
                {
                    args = args.first(param_count);
                }
                (void)record_external_param_targets(
                    rec.callee_usr,
                    args,
                    ctx.fn_key,
                    site_file,
                    site);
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
                const std::vector<CXCursor> fn_args = ctor_arguments(c, ref);
                if (fn_args.empty())
                {
                    return;
                }
                // 实参目标桥（只对函数目标实参位直配；与 call_site 同款
                // 宁漏勿猜边界）。
                // 体内采集：构造体是 CXXConstructor（external_instance_body
                // 的 ParmDecl 枚举与 CallExpr 扫描对构造体同样成立）。
                if (record_external_param_targets(
                        host_usr,
                        fn_args,
                        ctx.fn_key,
                        site_file,
                        site))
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

    } // namespace collect_detail

} // namespace cg::analysis
