/**
 * @module cg.analysis.collect.decls
 *
 * @brief 走查器继承链的声明期采集层：字段与形参声明、容器元素槽、初始化、
 *        存储消费、出参壳绑定、界外实例化体。类 WalkerDecls 继承 WalkerTypes。
 */
export module cg.analysis.collect.decls;

import std;
import cg.util;
import cg.clang.capi.model;
import cg.clang.capi.cursor;
import cg.analysis.model;
import cg.analysis.collect.common;
import cg.analysis.collect.types;

export namespace cg::analysis
{

    namespace collect_detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct WalkerDecls : public WalkerTypes
        {
            using WalkerTypes::WalkerTypes;

            /**
             * @brief 壳拷贝/move 构造的 pointee 别名边（返回槽壳透传）。
             *
             * @internal `return 壳变量;` / `Box b = a;` 在 AST 是拷贝/move
             *           构造调用（无 T* 形参位，构造穿透臂整档 no-op）——
             *           此前 #ret 槽零行，返回链断在中继第一跳（消费方
             *           return_flow 边建而值空）。源操作数解到槽引用（局部/
             *           形参记函数域裸名、字段记 @fld 描述符）且自身静态类型
             *           命中指针式壳判据时，槽发 LocalCopy 别名行到源壳变量
             *           槽（pointee 语义，与构造穿透及工厂赋值臂同惯例）——
             *           源槽自身的证据链（return_flow 中继 / 出参写回终态）
             *           经函数内传播并入。绝不发壳自身静态类型；源不可寻址（跨
             *           函数体声明等）不发（宁漏勿猜）。
             */
            void shell_copy_source_alias(
                const CXCursor&    expr,
                const CXCursor&    ctor,
                const std::string& owner,
                const std::string& var);

            /**
             * @brief 容器下标写（形态 3 注册表）：lhs[k] = &fn / lhs[k] =
             * fn。
             *
             * @internal LHS 是界外 operator[] 调用，容器元素槽（记录元素或
             * gate_only 可调用元素）的动态写入证据：函数 key 进
             * "#elem:`<容器>`" 槽。经变量中转的 RHS 不透（宁漏勿猜）。
             * @return LHS 是否为下标写形态——形态命中即终结本语句处理（无论
             *         是否发射：下标写不是指针/字段线索，不落下方任何路径）。
             */
            bool consume_container_index_write(
                const CXCursor&              c,
                const std::vector<CXCursor>& kids,
                const CXCursor&              rhs,
                const Ctx&                   ctx);

            /**
             * @brief 件三（逃逸集·写侧）：裸数组/指针下标写。
             *
             * @internal slot[i] = <函数目标>（含 void* 转型形态）——目标离开
             * 具名槽体系进入逃逸面。锚点 = 下标基名（域：全局优先、函数域
             * 兜底），Low 置信 escaped_store；读侧（indirect_call 的下标锚
             * 点）按同锚点 join 出逃逸候选边。宁漏勿猜：经变量中转的 RHS
             * 不透。
             * @return LHS 是否为下标写形态——形态命中即终结本语句处理（下标
             *         写不走字段/局部槽路径）。
             */
            bool consume_escaped_store(
                const CXCursor&              c,
                const std::vector<CXCursor>& kids,
                const CXCursor&              rhs,
                const Ctx&                   ctx);

            /**
             * @brief 字段声明：记录其声明类型（owner = 记录，不是函数）。
             */
            void field_decl(const CXCursor& c);

            /**
             * @brief 出参包装壳构造登记绑定（自定义包装句柄`<T>` v(pp)
             * 形态）。
             *
             * @internal 出参包装类结构判据（is_outparam_wrapper_class，零名字）
             * 识别类；ctor_param_pos 指出 T** 槽实参位。绑定表按 (fn_key,
             * 壳变量名) 记 {出参槽, 写回方法名}；写回在 call_site
             * 侧按同名接收者
             * + 写回方法名双校验触发。花括号初始化（InitListExpr 包装不折叠成
             * Constructor 引用的 CallExpr）与 bind() 方法绑定不在本形态——
             * fallback 清单，宁漏勿误。
             */
            [[nodiscard]]
            auto bind_outparam_shell(
                const CXCursor&    expr,
                const CXCursor&    ctor,
                const std::string& fn_key,
                const std::string& var) -> bool;

            /**
             * @brief 容器下标取（形态 3）：auto h = c[k]; 的元素槽继承发射。
             *
             * @internal init 是界外 operator[] 调用且源容器元素槽已注册：局部
             *           函数指针槽继承容器元素槽（函数内引用传播，同容器拷贝流
             *           范式——目标集沿 related_var 流动）。
             */
            void emit_elem_index_read(
                const CXCursor&                  init,
                const Ctx&                       ctx,
                const std::string&               var,
                const cg::clang::SourceLocation& loc);

            void parameter(const CXCursor& c, Ctx& ctx);

            /**
             * @brief 断链 2：壳槽写入 RHS 的 pointee 证据解析（ctor 初始化列表
             *        与 operator= 调用两条 AST 路径共用）。
             *
             * @internal RHS 归一到槽别名或待递归表达式：花括号/裸壳构造暴露为
             * 壳构造调用——T* 位实参（shell_pointee_argument）是 pointee 直接证
             * 据，无 T* 位（壳 move/拷贝构造）时恰一实参即源壳（壳到壳搬运：
             * 源槽类型集已是 pointee
             * 语义，与构造穿透同惯例）；std::move/forward 剥壳；
             * DeclRef/MemberRef 落槽别名（裸名由调用方 @fnv 编码携带写函数域，
             * @fld/@gvar 自带域）；其余（new 等）交 hint_from_expr 递归保级。
             * 返回 (别名或空串, 别名空时的 hint_from_expr 输入)。
             */
            [[nodiscard]]
            auto shell_store_rhs(const CXCursor& init, const Ctx& ctx)
                -> std::pair<std::string, CXCursor>;

            /**
             * @brief ctor 初始化列表普通字段（非壳）的写侧采集臂。
             *
             * @internal 与函数体字段写（assignment）逐字段同语义：RHS 三件套
             * （expr_type_keys / ref_var_name / call_result_key），类型键非空时
             * 只发类型证据，否则发传播边；related_var 裸名以 @fnv 编码携带构造
             * 函数域（字段槽 owner 是记录，裸名在记录域找不到形参/局部行），全
             * 局变量源镜像赋值侧改 @gvar 编码，字段源 @fld 描述符原样。花
             * 括号单元素剥一层与圆括号同路（实测同形态）；数组/多元素花括
             * 号、字面量、取址下标等不透 RHS 三通道全空不发（宁漏勿猜）；多实
             * 参值字段以整个构造调用表达式为 RHS，不按参拆分；同名遮蔽 RHS 的
             * 引用按 clang_getCursorReferenced 解析到 ParmDecl（按拼写配对会把
             * 字段自身错当源，探针实测），lambda 域遮蔽由 slot_ref_of 的跨域闸
             * 拦截。类内默认初始化器（NSDMI）是 FieldDecl 子表达式形态，不经
             * 本臂（范围锁定，探针已证形态）。
             */
            void ctor_plain_field_init(
                const std::string&               owner,
                const std::string&               var,
                const cg::clang::SourceLocation& loc,
                const CXCursor&                  init,
                const Ctx&                       ctx);

            /**
             * @brief operator= 调用形态的槽写入：字段、局部/全局变量与
             *        容器元素的下标写入，从 RHS 取直接函数目标键或传播边。
             */
            void operator_assign_fn_target(const CXCursor& c, const Ctx& ctx);

            /**
             * @brief 件三（逃逸集·读侧）：被调表达式剥转型后是裸下标取元。
             *
             * @internal ((IFn)slot[0])(1) 形态——锚点 = 下标基名（全局域优
             *           先），与写侧 escaped_store 同锚点 join；域经
             *           receiver_owner_key 携带。
             */
            void escaped_read_anchor(
                CallSiteRec&    rec,
                const CXCursor& first_kid)
            {
                const CXCursor bare = strip_casts(first_kid);
                if (cg::clang::kind(bare) != CXCursor_ArraySubscriptExpr)
                {
                    return;
                }
                const std::vector<CXCursor> bk = direct_children(bare);
                if (bk.empty())
                {
                    return;
                }
                const CXCursor    base = unwrap_expr(bk.front());
                const std::string nm = ref_var_name(base);
                if (nm.empty())
                {
                    return;
                }
                rec.callee_expr = nm;
                const std::string gk_esc = resolve_slot_owner(base);
                if (!gk_esc.empty())
                {
                    rec.receiver_owner_key = gk_esc;
                }
            }

            /**
             * @brief 容器下标直接调用（形态 3）：handlers[k]()。
             *
             * @internal 被调表达式是界外 operator[] 调用，callee_expr 取
             *           "#elem:<容器变量名>"（消费侧按该键查容器元素槽的目标
             *           集）。全局容器跨函数域——写侧（声明注册/动态写入）
             *           落在 variable||name|file 全局域，读侧此前只查函数域导
             *           致 join 落空。域序列化：全局域优先、函数域兜底；全局
             *           域命中时 owner 记入 receiver_owner_key（消费侧 owner 选
             *           择优先它）。
             * @return 被调表达式是否为 operator[] 调用形态——形态命中即发射
             *         站点行并终结调用方处理。
             */
            bool try_container_elem_call(
                CallSiteRec&       rec,
                const CXCursor&    callee,
                const std::string& fn_key);

            /**
             * @brief 出参壳写回（v.Set(e) -> 出参槽的 OutParamFlow 行）。
             *
             * @internal
             * 变量一致判据：接收者名必须命中本函数构造期登记的绑定表，
             * 且被调用方法名等于出参包装判据的写回方法名；e 的证据沿用
             * expr_type_keys / ref_var_name / call_result_key
             * 三件套（无直接类型
             * 时留传播边，由传播（函数内/全局）从源槽取得）。
             */
            void outparam_writeback_call(
                const CallSiteRec& rec,
                const CXCursor&    c,
                const Ctx&         ctx);

            /**
             * @brief 容器元素流线索的发射：以容器元素槽为相关变量发一条中等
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
             * @brief 容器元素 range-for 链接行：CXCursor_CXXForRangeStmt
             * 直接子恰 三个（range 声明 / range 初始化式 / body，fac-llvm
             * 源码级核实；kind 225 是独立语句种类，永不命中 ForStmt case——
             *        预研 v1 的核心教训）。
             *
             * @internal 链接行 var_name = 循环变量、related_var =
             * "#elem:`<容器引用>`"（裸容器名或 @fld 字段描述符），由 propagate
             * 的函数内阶段解析拷贝——循环变量槽获得元素槽的写集类型，range-for
             * 位点的
             * 虚调用接收者因此拿到动态证据。容器必须先完成声明期登记（局部/
             * 形参在函数域、字段在记录域），未登记不发行。
             */
            void for_range_stmt(const CXCursor& c, const Ctx& ctx);

            /**
             * @brief 界外模板实例化体的轻量采集（件一）。
             *
             * @internal 只找"callee 引用本函数形参"的调用点（重载调用
             * comp(a,b) 的 callee 是 DeclRef(形参)；operator 形态
             * comp.operator() 的 callee 是 MemberRef、base 是 DeclRef(形参)）。
             * 形参序号用 ParmDecl 在函数 children 里的出现序（与调用实参对位
             * 同一序系）。门控：单 TU 2000 条，超限置 capped 停止（如实外露）。
             */
            void external_instance_body(
                const CXCursor&    fn,
                const std::string& entry_caller = {});

            /**
             * @brief 界外模板实例调用点的实参目标桥：按显式实参位把函数目标键
             *        记入 external_param_args。
             *
             * @param host_usr   界外实例声明的 USR，作为与实例体内采集对齐的
             *                   join 锚。
             * @param args       与形参位一一对应的显式实参序列。
             * @param caller_key 调用点所属函数键。
             * @param site_file  调用点所在文件。
             * @param site       调用点位置。
             * @return 是否至少记下一条目标。
             *
             * @internal 实参先经透明转发归一，再交 function_target_key 取目标
             *           键；取键为空（非函数目标、界外目标或无法确认的包装）
             *           如实跳过，宁漏勿猜。只对调用方已筛好的显式实参位直配，
             *           默认参数与实参多于形参的形态由调用方截断。
             */
            [[nodiscard]]
            bool record_external_param_targets(
                const std::string&               host_usr,
                std::span<const CXCursor>        args,
                const std::string&               caller_key,
                const std::string&               site_file,
                const cg::clang::SourceLocation& site);

            /**
             * @brief 递归扫描实例化体，落"对形参的调用点"（external_invokes）
             *        与"形参转发到下层实例化体"的级联桥（必修一/二），
             *        以及界外字段槽的 def/use（件一）。
             *
             * @internal 级联（libc++ 实证形态）：sort 体内 `__sort_impl(first,
             * last, __comp)`——callee 是下层界外实例 decl（DeclRef 指向实例），
             * 实参是对本 host 形参的直接 DeclRef（无 forward 包裹；有包裹时
             * 剥壳后仍是 DeclRef）。此时：a) 记转发 ExternalParamArgRec
             * {host=下层 usr, param=下层形参位,
             * target="ext#`<本host>`#`<i>`"}； b) 对下层实例递归
             * external_instance_body（体内再采 invoke/再 级联）。target 的
             * "ext#" 前缀占位由消费侧（indirect_commit）
             * 不动点解析（graph.build.ixx）。
             *
             * 界外字段槽（stdexec 实测形态：__execute 字段的存与调都在界外
             * 实例体内）——编码完全复用 ext# 占位机制，消费侧零改动：
             * a) def（形参字段的函数指针字段被赋函数目标，如
             *    `op->__execute = [](...){...}`）：param_args{host="fld#"+
             *    FieldDecl USR, param=0, caller=entry_caller, target=函数键}；
             * b) use（形参的函数指针字段被调用，如 `task->__execute(t)`）：
             *    invoke{host=本 host, param=接收者形参序} + param_args{同
             *    host/param, target="ext#fld#`<usr>`#0"}——接收者形参槽的目标
             *    集即该字段槽的目标集。FieldDecl USR 用 @/字母数字（无 '#'，
             *    rfind('#') 解析安全）。RHS 非函数目标（一元 + 转指针等深
             *    形态）不采——宁漏勿猜。
             */
            void collect_param_invokes(
                const CXCursor&                 node,
                const std::string&              host_usr,
                const cg::util::StringMap<int>& params,
                const std::string&              entry_caller = {});
        };

        void WalkerDecls::operator_assign_fn_target(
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
            const FlowDestination dest =
                flow_destination_of(kids.front(), ctx.fn_key);
            if (dest.owner_key.empty() || dest.var_name.empty())
            {
                return;
            }
            const FlowValue flow =
                flow_value_of(kids.back(), dest.owner_key, ctx.fn_key);
            if (flow.empty())
            {
                return;
            }
            if (flow.target_key.empty() && !is_callable_type(kids.front()))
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
            flow.apply_to(hint);
            if (dest.is_field)
            {
                hint.source = HintSource::FieldFlow;
                hint.confidence = Confidence::Medium;
                hint.fallback_reason = "field_flow";
            }
            else if (dest.is_elem)
            {
                hint.source = HintSource::ContainerElemFlow;
                hint.confidence = flow.target_key.empty() ? Confidence::Medium
                                                          : Confidence::High;
                hint.fallback_reason = "elem_index_write";
            }
            else
            {
                hint.source = HintSource::LocalCopy;
                hint.confidence = Confidence::Medium;
                hint.fallback_reason = "local_assignment_single";
            }
            emit_hint(std::move(hint));
        }

        void WalkerDecls::shell_copy_source_alias(
            const CXCursor&    expr,
            const CXCursor&    ctor,
            const std::string& owner,
            const std::string& var)
        {
            const std::vector<CXCursor> args = ctor_arguments(expr, ctor);
            if (args.size() != 1)
            {
                return; // 多源构造无唯一别名面
            }
            const CXCursor     src = unwrap_expr(strip_casts(args.front()));
            const CXCursorKind sk = cg::clang::kind(src);
            if ((sk != CXCursor_DeclRefExpr && sk != CXCursor_MemberRefExpr)
                || !typed_pointer_shell(src))
            {
                return;
            }
            const auto slot = slot_ref_of(src);
            if (!slot.has_value() || slot->var_name.empty())
            {
                return;
            }
            const CXCursor src_decl = cg::clang::referenced(src);
            if (cg::clang::is_null(src_decl) || cross_fn_body_decl(src_decl))
            {
                return;
            }
            TypeHintRec hint =
                make_hint(owner, var, cg::clang::location(args.front()));
            hint.source = HintSource::LocalCopy;
            hint.confidence = Confidence::Medium;
            hint.related_var =
                slot->owner_key.empty()
                    ? slot->var_name
                    : encode_field_slot(slot->owner_key, slot->var_name);
            hint.fallback_reason = "shell_pointee_flow";
            emit_hint(std::move(hint));
        }

        bool WalkerDecls::consume_container_index_write(
            const CXCursor&              c,
            const std::vector<CXCursor>& kids,
            const CXCursor&              rhs,
            const Ctx&                   ctx)
        {
            const CXCursor sub_lhs = unwrap_expr(kids[0]);
            if (cg::clang::kind(sub_lhs) != CXCursor_CallExpr)
            {
                return false;
            }
            const CXCursor op = cg::clang::referenced(sub_lhs);
            if (cg::clang::is_null(op)
                || cg::clang::kind(op) != CXCursor_CXXMethod
                || cg::clang::spelling(op) != "operator[]")
            {
                return false;
            }
            const std::vector<CXCursor> sk = direct_children(sub_lhs);
            if (sk.empty() || ctx.fn_key.empty())
            {
                return true;
            }
            const FlowDestination dest =
                flow_destination_of(sub_lhs, ctx.fn_key);
            if (!dest.is_elem)
            {
                return true;
            }
            const FlowValue flow =
                flow_value_of(rhs, dest.owner_key, ctx.fn_key);
            if (flow.empty())
            {
                return true;
            }
            if (flow.target_key.empty()
                && !container_elem_is_callable(sk.front()))
            {
                return true;
            }
            const cg::clang::SourceLocation sloc = cg::clang::location(c);
            const std::string               sfile = norm(sloc);
            if (!under_roots(sfile, opt))
            {
                return true;
            }
            TypeHintRec hint = make_hint(dest.owner_key, dest.var_name, sloc);
            flow.apply_to(hint);
            hint.source = HintSource::ContainerElemFlow;
            hint.confidence =
                flow.target_key.empty() ? Confidence::Medium : Confidence::High;
            hint.fallback_reason = "elem_index_write";
            emit_hint(std::move(hint));
            return true;
        }

        bool WalkerDecls::consume_escaped_store(
            const CXCursor&              c,
            const std::vector<CXCursor>& kids,
            const CXCursor&              rhs,
            const Ctx&                   ctx)
        {
            if (ctx.fn_key.empty())
            {
                return false;
            }
            const CXCursor lhs_arr = unwrap_expr(strip_casts(kids[0]));
            if (cg::clang::kind(lhs_arr) != CXCursor_ArraySubscriptExpr)
            {
                return false;
            }
            const std::vector<CXCursor> bk = direct_children(lhs_arr);
            if (!bk.empty())
            {
                const CXCursor    base = unwrap_expr(bk.front());
                const std::string nm = ref_var_name(base);
                if (!nm.empty())
                {
                    const std::string gk_esc = resolve_slot_owner(base);
                    const std::string owner =
                        gk_esc.empty() ? ctx.fn_key : gk_esc;
                    const FlowValue flow =
                        flow_value_of(strip_casts(rhs), owner, ctx.fn_key);
                    if (!flow.empty()
                        && (!flow.target_key.empty()
                            || is_callable_type(kids[0])))
                    {
                        const cg::clang::SourceLocation eloc =
                            cg::clang::location(c);
                        TypeHintRec esc_hint = make_hint(owner, nm, eloc);
                        flow.apply_to(esc_hint);
                        esc_hint.source = HintSource::LocalCopy;
                        esc_hint.fallback_reason = "escaped_store";
                        emit_hint(std::move(esc_hint));
                    }
                }
            }
            return true;
        }

        void WalkerDecls::field_decl(const CXCursor& c)
        {
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt))
            {
                return;
            }
            const std::string owner =
                record_key_of_decl(cg::clang::semantic_parent(c));
            const std::string var = cg::clang::spelling(c);
            if (owner.empty() || var.empty())
            {
                return;
            }
            const std::string static_key = declared_type_key(c);
            // 声明类型是壳类模板实例时追加 pointee 实参记录 key（槽静
            // 态面的语义面：壳主模板键解析不出证明界，消费侧
            // （family_type_allowed）按实参键立界、壳键跳过）。判据与
            // describe_receiver 的接收者剥壳同源（透传判据收敛，零名字
            // 参与）；界外壳由实参独自承载静态面。
            const std::string shell_pointee = shell_pointee_key(c);
            TypeHintRec       hint = make_hint(owner, var, loc);
            if (!static_key.empty())
            {
                hint.static_types.push_back(static_key);
            }
            if (!shell_pointee.empty())
            {
                hint.static_types.push_back(shell_pointee);
            }
            emit_hint(std::move(hint));
            // 声明期容器元素槽：字段容器以声明记录为槽所有者；
            // 函数指针/std::function 元素 gate_only（同局部变量侧）。
            if (is_std_container(c))
            {
                const std::string ek = container_elem_key(c);
                register_container_elem(
                    owner,
                    var,
                    ek,
                    loc,
                    ek.empty() && container_elem_is_callable(c));
            }
        }

        auto WalkerDecls::bind_outparam_shell(
            const CXCursor&    expr,
            const CXCursor&    ctor,
            const std::string& fn_key,
            const std::string& var) -> bool
        {
            if (fn_key.empty() || var.empty()
                || var == std::string{return_slot})
            {
                return false;
            }
            const CXCursor cls = pattern_class_of(ctor);
            if (cg::clang::is_null(cls))
            {
                return false;
            }
            const std::string key = cg::clang::usr(cls);
            auto              it = wrapper_cache_.find(key);
            if (it == wrapper_cache_.end())
            {
                it = wrapper_cache_.emplace(key, is_outparam_wrapper_class(cls))
                         .first;
            }
            if (!it->second.has_value())
            {
                return false;
            }
            const OutparamWrapper&      w = *it->second;
            const std::vector<CXCursor> args = ctor_arguments(expr, ctor);
            if (static_cast<int>(args.size()) <= w.ctor_param_pos)
            {
                return false;
            }
            const auto slot = slot_ref_of(args[w.ctor_param_pos]);
            if (!slot.has_value() || slot->var_name.empty())
            {
                return false;
            }
            OutparamBinding binding;
            binding.owner_key =
                slot->owner_key.empty() ? fn_key : slot->owner_key;
            binding.var_name = slot->var_name;
            binding.writeback = w.writeback;
            outparam_bindings_.emplace(
                cg::util::compose_key(fn_key, var),
                std::move(binding));
            return true;
        }

        void WalkerDecls::emit_elem_index_read(
            const CXCursor&                  init,
            const Ctx&                       ctx,
            const std::string&               var,
            const cg::clang::SourceLocation& loc)
        {
            const CXCursor op = cg::clang::referenced(init);
            if (cg::clang::is_null(op)
                || cg::clang::kind(op) != CXCursor_CXXMethod
                || cg::clang::spelling(op) != "operator[]")
            {
                return;
            }
            const std::vector<CXCursor> sk = direct_children(init);
            if (sk.empty())
            {
                return;
            }
            // 源容器域解析——局部（函数域）与全局（variable|| 域）两查；
            // 全局源的 related 编码带域（@fld|`<域>`|`<名>`，decode
            // 按携带域 解析——跨函数 join 的锚）。
            const auto sref = slot_ref_of(unwrap_expr(sk.front()));
            if (!sref.has_value() || sref->var_name.empty())
            {
                return;
            }
            const std::string  gk = resolve_slot_owner(sk.front());
            const std::string& src = sref->var_name;
            const std::string  domain =
                !gk.empty()
                    ? gk
                    : (!sref->owner_key.empty() ? sref->owner_key : ctx.fn_key);
            const bool local = domain == ctx.fn_key;
            if (!elem_slot_registered(domain, src))
            {
                return;
            }
            TypeHintRec hint = make_hint(ctx.fn_key, var, loc);
            hint.source = HintSource::ContainerElemFlow;
            hint.confidence = Confidence::Medium;
            hint.fallback_reason = "elem_index_read";
            hint.related_var = encode_container_elem_slot(
                local
                    ? std::string_view{src}
                    : std::string_view{std::format("@fld|{}|{}", domain, src)});
            emit_hint(std::move(hint));
        }

        void WalkerDecls::parameter(const CXCursor& c, Ctx& ctx)
        {
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt) || ctx.fn_key.empty())
            {
                ++ctx.param_index;
                return;
            }
            if (cross_fn_body_decl(c))
            {
                return;
            }
            const std::string var = cg::clang::spelling(c);
            if (!var.empty())
            {
                const std::string static_key = declared_type_key(c);
                // 壳类模板形参（AcmePtr<T>/AcmeOutPtr<T> 出参壳同构
                // 形态）的静态面追加 pointee 实参 key：槽静态面由此可
                // 立证明界（壳主模板键由消费侧跳过），出参写回/扇投
                // 的 may 并集不再经壳槽无界扩散。判据与 field_decl 同
                // 源；界外壳由实参独自承载静态面。
                const std::string shell_pointee = shell_pointee_key(c);
                TypeHintRec       hint = make_hint(ctx.fn_key, var, loc);
                if (!static_key.empty())
                {
                    hint.static_types.push_back(static_key);
                }
                if (!shell_pointee.empty())
                {
                    hint.static_types.push_back(shell_pointee);
                }
                hint.source = HintSource::ParamFlow;
                hint.confidence = Confidence::Medium;
                hint.fallback_reason = "param_flow_single";
                hint.param_index = ctx.param_index;
                emit_hint(std::move(hint));
                // 形参声明行（Declared，静态面载体）：ParamFlow 行的
                // static_types 落库时被丢弃（写侧只持久化 Declared 行
                // 的静态面），补发一行与局部变量/字段同机制的声明行，
                // 传播侧形参槽才立得起族边裁剪的静态面——无面的形参
                // 槽对 may 族并集不设防，唯一决议被并集稀释（0.7 降
                // 0.4）、真实现类型与污染类型同批进出。两行以 source
                // 区分（UNIQUE 键含 source），互不覆写。
                if (!static_key.empty() || !shell_pointee.empty())
                {
                    TypeHintRec decl = make_hint(ctx.fn_key, var, loc);
                    if (!static_key.empty())
                    {
                        decl.static_types.push_back(static_key);
                    }
                    if (!shell_pointee.empty())
                    {
                        decl.static_types.push_back(shell_pointee);
                    }
                    emit_hint(std::move(decl));
                }
                // 容器形参的元素槽：source 用 Declared（静态面载体；
                // param_index 恒 -1——"#elem:" 槽不做 #p{i} 实参寻址），
                // 跨函数的元素动态证据不在本层范围。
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
            }
            ++ctx.param_index;
        }

        auto WalkerDecls::shell_store_rhs(const CXCursor& init, const Ctx& ctx)
            -> std::pair<std::string, CXCursor>
        {
            CXCursor rhs = unwrap_expr(strip_casts(init));
            if (cg::clang::kind(rhs) == CXCursor_InitListExpr)
            {
                std::vector<CXCursor> real;
                for (const CXCursor& ck : direct_children(rhs))
                {
                    if (!is_type_ref(ck))
                    {
                        real.push_back(ck);
                    }
                }
                if (real.size() == 1)
                {
                    rhs = unwrap_expr(strip_casts(real.front()));
                }
            }
            if (cg::clang::kind(rhs) == CXCursor_CallExpr)
            {
                const CXCursor rr = cg::clang::referenced(rhs);
                if (!cg::clang::is_null(rr)
                    && cg::clang::kind(rr) == CXCursor_Constructor)
                {
                    const CXCursor pointee = shell_pointee_argument(rhs, rr);
                    if (!cg::clang::is_null(pointee))
                    {
                        rhs = unwrap_expr(strip_casts(pointee));
                    }
                    else
                    {
                        // 壳 move/拷贝构造（f_{std::move(s)} 暴露为壳构造调
                        // 用）：恰一实参即源壳，槽到槽搬运。
                        const std::vector<CXCursor> args =
                            ctor_arguments(rhs, rr);
                        std::vector<CXCursor> real;
                        for (const CXCursor& a : args)
                        {
                            if (!is_type_ref(a))
                            {
                                real.push_back(a);
                            }
                        }
                        if (real.size() != 1)
                        {
                            return {{}, CXCursor{}}; // 零/多实参：不猜
                        }
                        rhs = unwrap_expr(strip_casts(real.front()));
                    }
                }
                else if (
                    !cg::clang::is_null(rr)
                    && cg::clang::kind(rr) == CXCursor_CXXMethod
                    && cg::clang::is_static_method(rr))
                {
                    // 断链 5（写侧）：静态方法壳工厂（`p = 类::Attach(arg)`
                    // 与 ctor-init `f_{类::Attach(arg)}`）——T* 位实参即
                    // pointee 证据，折叠成实参表达式走下方既有归一（别名或
                    // hint_from_expr 保级）；判据不过时 RHS 保持工厂调用原
                    // 样：ref_var_name 取不到名字，hint_from_expr 侧形状闸
                    // 再拦（双闸收敛到不发）。
                    const CXCursor pointee =
                        shell_factory_pointee_argument(rhs, rr);
                    if (!cg::clang::is_null(pointee))
                    {
                        rhs = unwrap_expr(strip_casts(pointee));
                    }
                }
            }
            rhs = unwrap_expr(strip_casts(identity_wrapper_operand(rhs)));
            const std::string alias = ref_var_name(rhs);
            if (!alias.empty())
            {
                if (alias.find('|') == std::string::npos)
                {
                    // 裸名是写函数域的形参/局部——@fnv 编码携带域。
                    return {encode_fn_var_slot(ctx.fn_key, alias), CXCursor{}};
                }
                return {alias, CXCursor{}};
            }
            return {{}, rhs};
        }

        void WalkerDecls::ctor_plain_field_init(
            const std::string&               owner,
            const std::string&               var,
            const cg::clang::SourceLocation& loc,
            const CXCursor&                  init,
            const Ctx&                       ctx)
        {
            CXCursor rhs = unwrap_expr(strip_casts(init));
            if (cg::clang::kind(rhs) == CXCursor_InitListExpr)
            {
                std::vector<CXCursor> real;
                for (const CXCursor& ck : direct_children(rhs))
                {
                    if (!is_type_ref(ck))
                    {
                        real.push_back(ck);
                    }
                }
                if (real.size() == 1)
                {
                    rhs = unwrap_expr(strip_casts(real.front()));
                }
            }
            std::vector<std::string> keys = expr_type_keys(rhs);
            const FlowValue flow = flow_value_of(rhs, owner, ctx.fn_key);
            if (!flow.target_key.empty())
            {
                push_type_key(keys, flow.target_key);
            }
            if (keys.empty() && flow.empty())
            {
                return;
            }
            TypeHintRec hint = make_hint(owner, var, loc);
            hint.type_keys = keys;
            hint.source = HintSource::FieldFlow;
            hint.confidence = Confidence::Medium;
            hint.fallback_reason = "ctor_init_flow";
            if (keys.empty())
            {
                hint.related_var = flow.related_var;
                hint.related_key = flow.related_key;
            }
            emit_hint(std::move(hint));
        }

        bool WalkerDecls::try_container_elem_call(
            CallSiteRec&       rec,
            const CXCursor&    callee,
            const std::string& fn_key)
        {
            if (cg::clang::kind(callee) != CXCursor_CallExpr)
            {
                return false;
            }
            const CXCursor op = cg::clang::referenced(callee);
            if (cg::clang::is_null(op)
                || cg::clang::kind(op) != CXCursor_CXXMethod
                || cg::clang::spelling(op) != "operator[]")
            {
                return false;
            }
            const std::vector<CXCursor> sk = direct_children(callee);
            if (!sk.empty())
            {
                const CXCursor    src_expr = unwrap_expr(sk.front());
                const std::string src = ref_var_name(src_expr);
                if (!src.empty())
                {
                    const std::string gk = resolve_slot_owner(src_expr);
                    if (!gk.empty() && elem_slot_registered(gk, src))
                    {
                        rec.callee_expr =
                            std::string{container_elem_slot_prefix} + src;
                        rec.receiver_owner_key = gk;
                    }
                    else if (elem_slot_registered(fn_key, src))
                    {
                        rec.callee_expr =
                            std::string{container_elem_slot_prefix} + src;
                    }
                }
            }
            out.call_sites.push_back(std::move(rec));
            return true;
        }

        void WalkerDecls::outparam_writeback_call(
            const CallSiteRec& rec,
            const CXCursor&    c,
            const Ctx&         ctx)
        {
            if (outparam_bindings_.empty() || rec.receiver_name.empty()
                || ctx.fn_key.empty())
            {
                return;
            }
            const auto it = outparam_bindings_.find(
                cg::util::compose_key(ctx.fn_key, rec.receiver_name));
            if (it == outparam_bindings_.end()
                || rec.callee.name != it->second.writeback)
            {
                return;
            }
            const std::vector<CXCursor> kids = direct_children(c);
            if (kids.size() < 2)
            {
                return; // 写回方法恰 1 形参，首实参即写回值
            }
            const CXCursor           value = identity_wrapper_operand(kids[1]);
            std::vector<std::string> keys = expr_type_keys(value);
            const std::string        related_var = ref_var_name(value);
            const std::string        related_key = call_result_key(value);
            const cg::clang::SourceLocation loc = cg::clang::location(c);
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

        void WalkerDecls::for_range_stmt(const CXCursor& c, const Ctx& ctx)
        {
            if (ctx.fn_key.empty())
            {
                return;
            }
            const std::vector<CXCursor> kids = direct_children(c);
            if (kids.size() != 3
                || cg::clang::kind(kids[0]) != CXCursor_VarDecl)
            {
                return;
            }
            const std::string var = cg::clang::spelling(kids[0]);
            const std::string src =
                flow_value_of(kids[1], ctx.fn_key, ctx.fn_key).related_var;
            if (var.empty() || src.empty())
            {
                return;
            }
            bool registered = false;
            if (src.starts_with(field_slot_prefix))
            {
                const auto field = decode_field_slot(src);
                registered =
                    field.has_value()
                    && elem_slot_registered(field->first, field->second);
            }
            else if (src.starts_with(global_slot_prefix))
            {
                const auto global = decode_global_slot(src);
                registered =
                    global.has_value()
                    && elem_slot_registered(global->first, global->second);
            }
            else
            {
                registered = elem_slot_registered(ctx.fn_key, src);
            }
            if (!registered)
            {
                return;
            }
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt))
            {
                return;
            }
            emit_container_elem_flow(loc, ctx.fn_key, var, src);
        }

        void WalkerDecls::external_instance_body(
            const CXCursor&    fn,
            const std::string& entry_caller)
        {
            const std::string host_usr = cg::clang::usr(fn);
            if (host_usr.empty() || !ext_host_seen_.insert(host_usr).second)
            {
                return;
            }
            cg::util::StringMap<int> params;
            int                      ordinal = 0;
            for (const CXCursor& ch : param_decls_of(fn))
            {
                params.emplace(cg::clang::spelling(ch), ordinal++);
            }
            if (params.empty())
            {
                return;
            }
            // 只递归可含语句的节点，采集结果落实例桥记录。
            for_each_child(
                fn,
                [&](const CXCursor& ch)
                { collect_param_invokes(ch, host_usr, params, entry_caller); });
        }

        bool WalkerDecls::record_external_param_targets(
            const std::string&               host_usr,
            std::span<const CXCursor>        args,
            const std::string&               caller_key,
            const std::string&               site_file,
            const cg::clang::SourceLocation& site)
        {
            bool any_target = false;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string target = function_target_key(
                    identity_wrapper_operand(args[i]),
                    true);
                if (target.empty())
                {
                    continue;
                }
                any_target = true;
                out.external_param_args.push_back(
                    {.host_usr = host_usr,
                     .param_index = static_cast<int>(i),
                     .caller_key = caller_key,
                     .target_key = target,
                     .file = site_file,
                     .line = static_cast<int>(site.line),
                     .col = static_cast<int>(site.column)});
            }
            return any_target;
        }

        void WalkerDecls::collect_param_invokes(
            const CXCursor&                 node,
            const std::string&              host_usr,
            const cg::util::StringMap<int>& params,
            const std::string&              entry_caller)
        {
            for_each_child(
                node,
                [&](const CXCursor& ch)
                { collect_param_invokes(ch, host_usr, params, entry_caller); });
            // 件一 def：BinaryOperator 赋值——LHS 是形参的函数指针字段
            // （接收者为形参，含 "->" 与 "." 两形态）、RHS 剥出函数目标。
            if (cg::clang::kind(node) == CXCursor_BinaryOperator)
            {
                if (!ext_invoke_capped_)
                {
                    ext_field_def(node, params, entry_caller);
                }
                return;
            }
            if (cg::clang::kind(node) != CXCursor_CallExpr)
            {
                return;
            }
            if (ext_invoke_capped_)
            {
                return;
            }
            const std::vector<CXCursor> kids = direct_children(node);
            if (kids.empty())
            {
                return;
            }
            // 被调用表达式（首子）剥到 DeclRef：重载调用形态。
            CXCursor callee = unwrap_expr(kids.front());
            // 界外字段槽 use：callee 是 MemberRef 且 referenced 是
            // FieldDecl （函数指针字段调用，如
            // task->__execute(task,tid)）——先于 "comp.operator()" 的 base
            // 剥壳分支处理。
            if (cg::clang::kind(callee) == CXCursor_MemberRefExpr)
            {
                if (ext_field_use(node, callee, host_usr, params))
                {
                    return;
                }
                const std::vector<CXCursor> mk = direct_children(callee);
                if (!mk.empty())
                {
                    callee = unwrap_expr(mk.front());
                }
            }
            if (cg::clang::kind(callee) != CXCursor_DeclRefExpr)
            {
                return;
            }
            const CXCursor          ref = cg::clang::referenced(callee);
            const enum CXCursorKind ref_kind = cg::clang::kind(ref);
            if (ref_kind == CXCursor_ParmDecl)
            {
                const auto it = params.find(cg::clang::spelling(ref));
                if (it == params.end())
                {
                    return;
                }
                const cg::clang::SourceLocation loc = cg::clang::location(node);
                out.external_invokes.push_back(
                    {.host_usr = host_usr,
                     .param_index = it->second,
                     .file = norm(loc),
                     .line = static_cast<int>(loc.line),
                     .col = static_cast<int>(loc.column)});
                if (++ext_invoke_count_ > EXT_INVOKE_BUDGET)
                {
                    ext_invoke_capped_ = true;
                    out.ext_invoke_capped = true;
                }
                return;
            }
            // 级联：callee 是另一个界外模板实例（函数/方法），某实参是本
            // host 的形参 → 记转发并递归下层体内采集。
            if (ref_kind != CXCursor_FunctionDecl
                && ref_kind != CXCursor_CXXMethod)
            {
                return;
            }
            // 级联判据：callee 是界外头文件里的函数/方法定义即可。不查
            // specialized_template——本 libclang 对部分实例形态返回垃圾
            // （见 :1060 既有注释），而"界外 + 有定义 + 有形参转发"三重
            // 条件已足够窄（转发本身即守卫，宁漏勿猜）。
            const cg::clang::SourceLocation sub_loc = cg::clang::location(ref);
            const std::string               sub_file = norm(sub_loc);
            if (under_roots(sub_file, opt))
            {
                return;
            }
            if (!cg::clang::is_definition(ref))
            {
                return;
            }
            const std::string sub_usr = cg::clang::usr(ref);
            if (sub_usr.empty())
            {
                return;
            }
            const cg::clang::SourceLocation loc = cg::clang::location(node);
            const std::string               site_file = norm(loc);
            const int site_line = static_cast<int>(loc.line);
            const int site_col = static_cast<int>(loc.column);
            for (std::size_t i = 1; i < kids.size(); ++i)
            {
                const int ordinal = static_cast<int>(i - 1);
                CXCursor  arg = unwrap_expr(kids[i]);
                // forward/move 包裹：实参是对单参调用、其内层 DeclRef 是
                // 形参时剥到内层（libc++ 的 std::move(__comp) 形态）。
                if (cg::clang::kind(arg) == CXCursor_CallExpr)
                {
                    const std::vector<CXCursor> ak = direct_children(arg);
                    if (ak.size() == 2)
                    {
                        const CXCursor inner = unwrap_expr(ak.back());
                        if (cg::clang::kind(inner) == CXCursor_DeclRefExpr
                            && cg::clang::kind(cg::clang::referenced(inner))
                                   == CXCursor_ParmDecl)
                        {
                            arg = inner;
                        }
                    }
                }
                if (cg::clang::kind(arg) != CXCursor_DeclRefExpr)
                {
                    continue;
                }
                const CXCursor aref = cg::clang::referenced(arg);
                if (cg::clang::kind(aref) != CXCursor_ParmDecl)
                {
                    continue;
                }
                const auto it = params.find(cg::clang::spelling(aref));
                if (it == params.end())
                {
                    continue;
                }
                out.external_param_args.push_back(
                    {.host_usr = sub_usr,
                     .param_index = ordinal,
                     .caller_key = {},
                     .target_key =
                         std::format("ext#{}#{}", host_usr, it->second),
                     .file = site_file,
                     .line = site_line,
                     .col = site_col});
            }
            // 体内递归与占位转发解绑——callee 是界外实例定义即递归
            // （stdexec 深链构造用的是就地 lambda/复杂实参而非形参直传，
            // "实参必须形参"的窄判据只约束占位（防误连），不应挡住体内
            // invoke/def 采集（field 槽/就地 lambda 目标都在体内深处）。
            // 爆炸面由 ext_host_seen_（每 host 一次）与 budget 兜底。
            external_instance_body(ref, entry_caller);
        }

    } // namespace collect_detail

} // namespace cg::analysis
