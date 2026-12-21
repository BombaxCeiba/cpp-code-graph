/**
 * @module cg.analysis.collect.types
 *
 * @brief 走查器继承链的类型线索层：表达式类型键与转型声称目标、槽引用、
 *        出参包装类判据、壳实参位、透传包装登记、界外字段定义与使用。类
 *        WalkerTypes 继承 WalkerResolve。
 */
export module cg.analysis.collect.types;

import std;
import cg.util;
import cg.clang.capi.model;
import cg.clang.capi.cursor;
import cg.clang.capi.type;
import cg.analysis.model;
import cg.analysis.collect.common;
import cg.analysis.collect.resolve;

export namespace cg::analysis
{

    namespace collect_detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct WalkerTypes : public WalkerResolve
        {
            using WalkerResolve::WalkerResolve;

            /**
             * @brief 转型声称目标：指针转型在操作数
             *        无任何动态证据时，目标记录 key 直接接受为槽的类型声称。
             *
             * @internal 形态边界（AST 判据，不做文本猜测）：仅
             *           reinterpret_cast / static_cast / C 样式三种指针/引用
             *           转型——dynamic_cast 自带运行时下发语义（既有 CastDown
             *           判据维持）、const_cast 不改类型、值转型走
             * expr_type_keys 既有值档；操作数携带动态证据（new/值记录等，与
             *           hint_from_expr 转型臂的 operand_has_evidence 同一口
             *           径）时指针来源已知，返回空——既有 CastDown/传播语义
             *           逐字节保持。语义担保方是程序员的转型声称：声称行只落
             *           库不建边，槽终态无任何动态证据时才由传播侧填入（更强
             *           证据在场绝不覆盖）。
             */
            [[nodiscard]]
            auto cast_claim_target(const CXCursor& expr) -> std::string
            {
                const CXCursor     cur = unwrap_expr(expr);
                const CXCursorKind k = cg::clang::kind(cur);
                if (k != CXCursor_CXXStaticCastExpr
                    && k != CXCursor_CXXReinterpretCastExpr
                    && k != CXCursor_CStyleCastExpr)
                {
                    return {};
                }
                if (!cg::clang::is_pointer_or_reference(cur))
                {
                    return {}; // 值转型由 expr_type_keys 既有值档承载
                }
                const CXCursor operand = cast_operand(cur);
                if (cg::clang::is_null(operand))
                {
                    return {};
                }
                if (!expr_type_keys(strip_casts(cur)).empty())
                {
                    return {}; // 指针来源已知：既有转型证据语义不动
                }
                return record_key_of_decl(cg::clang::type_declaration(cur));
            }

            /**
             * @brief 出参包装类结构判据（替代对具体包装类型的点名）。
             *
             * 输入 ClassTemplate 主模板游标。own(i) := C 的直接
             * TemplateTypeParameter 子节点按序（深度 0；成员模板形参深度 1 天然
             * 排除）。dp(i) := canonical 为
             * Pointer(Pointer("type-parameter-0-`<i>`")) 且 i ∈ own；sp(i)
             * 同理一层。命中 = 四条合取：绑定构造——∃构造函数某形参
             * dp(i)，记形参序号 pos；存储字段——index 匹配的 dp 字段候选恰 1
             * 个（同一 i；静态成员 是 VarDecl 天然排除）；写回方法——
             * ∃非静态方法恰 1 形参 canonical 为 sp(i)（同一 i，
             *      方法名任意）；
             *   写回证明——写回方法体内存在 `*<存储字段> = <值>` 赋值
             *      （writes_through_deref）。
             * 多个 dp 绑定形参（binds>1）时 no-op 返回空；dp 字段候选 >1 时
             * 同理 no-op（宁漏勿误，两侧对称设防）。
             *
             * @internal soundness 边界：误收面由写回证明封杀（无写穿即非出
             * 参）；双 dp 字段候选的"绑 A 写 B"错位形态（构造绑
             * slot_、写回写 other_，四条判据机械全过但绑定槽从未被写）由存储
             * 字段唯一性封杀——首个匹配选法无法证明绑定目标，整类 no-op。
             * 明确 fallback（不命中，漏收方向）：绑定走 bind() 方法而非构造、非
             * 模板包装类、索引槽写回 slot[i]=v、写回形参 T&/智能指针、深度 ≥1
             * 绑定形参（成员模板构造，canonical 撞拼写被 own 下标拒）、双 dp 字
             * 段（含合法的同槽双字段，无法区分时一并放弃）。
             *
             * @return 命中时给出槽位映射（template_index/ctor_param_pos
             * 供调用点 实参对位）；未命中为空。
             */
            [[nodiscard]]
            static auto is_outparam_wrapper_class(const CXCursor& cls)
                -> std::optional<OutparamWrapper>;

            /** @brief 取址方法判据的 usr 缓存包装（消费方取址实参解析用）。 */
            [[nodiscard]]
            auto addressof_method(const CXCursor& m)
                -> std::optional<AddressofMethod>
            {
                const std::string key = cg::clang::usr(m);
                auto              it = addressof_cache_.find(key);
                if (it == addressof_cache_.end())
                {
                    it = addressof_cache_.emplace(key, is_addressof_method(m))
                             .first;
                }
                return it->second;
            }

            /**
             * @brief 透传壳声明类型的 pointee 记录
             * key（供接收者静态类型追加）。
             *
             * @internal 主模板命中透传判据且实参位是界内记录时返回实参记录
             *           key；实参非记录（标量/指针/界外函数类型）或判据不收敛
             *           时返回空——调用方不追加，站点行为与剥壳前一致（宁漏
             *           勿猜）。
             */
            [[nodiscard]]
            auto shell_pointee_key(const CXCursor& typed) -> std::string
            {
                const std::optional<int> arg = passthrough_pointee_index(typed);
                if (!arg.has_value())
                {
                    return {};
                }
                const CXCursor elem =
                    cg::clang::type_template_arg_declaration(typed, *arg);
                if (cg::clang::is_null(elem) || is_invalid_cursor(elem))
                {
                    return {};
                }
                return record_key_of_decl(elem);
            }

            /** @brief 键非空时按去重追加进类型键集。 */
            static void push_type_key(
                std::vector<std::string>& keys,
                const std::string&        key)
            {
                if (!key.empty())
                {
                    cg::util::push_unique(keys, key);
                }
            }

            /** @brief 表达式值可能携带的动态记录类型集（采集层）。 */
            [[nodiscard]]
            auto expr_type_keys(const CXCursor& e) -> std::vector<std::string>;

            /**
             * @brief 表达式指向的变量/字段槽（穿透显式转型与一层取址；解引用
             *        为授权形态）。
             *
             * @internal "实参变量/字段域可解析"（出参写回与取址实参共同依赖）
             * 的底座：
             * `x` / `&x` -> 所在函数域的变量名；`this->f` / `obj.f` / `&obj.f`
             * -> 字段名 + 声明记录域（字段槽以声明记录为所有者，与
             * field_target_of 同口径）。解引用 `*p` 是双形态的第二臂，默认关
             * 闭（既有消费面零变化）：授权开启时要求唯一操作数指向 record 的
             * 一级指针（pointee_is_record；二级指针/内建 pointee/函数指针全部
             * 拒绝），穿透后与 `x` 同槽——`*p`（p:T* 槽）求值=指向对象本身，
             * 传给 record 引用/指针形参后新槽语义=同一对象类型集，与 `&x` 同
             * 槽论证对称。callee 形参引用/指针闸不在本函数（无 callee 语境），
             * 由 fill_arg_records 的 deref 分支把关（值切片防线）。其余形态
             * （再解引用、下标、调用结果）为空——&obj 的对象侧证据仍由
             * AddressOfObject 线索承载。DeclRef 目标声明跨函数体（lambda 体内
             * 声明遮蔽外层名字）时返回空——cross_fn_body_decl 闸。
             */
            [[nodiscard]]
            auto slot_ref_of(const CXCursor& e, const bool deref = false)
                -> std::optional<SlotRef>;

            /**
             * @brief 传播边目标的名字：裸变量名原样；字段实参记"字段名+域"
             *        （行为修正：此前只认
             * DeclRefExpr，字段实参记空名）。
             *
             * @internal `&x` 剥一层取址后与 `x` 同槽（槽对象语义：指向物相同，
             * 上下文不敏感并集方向一致）；字段返回 @fld
             * 描述符（decode_field_slot 解码），由传播阶段（函数内/全局）
             * 按记录域解析。`set(static_cast<I*>(p))` 的实参 传播目标是 p
             * 而不是转型目标类型。
             */
            [[nodiscard]]
            auto ref_var_name(const CXCursor& e) -> std::string
            {
                const auto slot = slot_ref_of(e);
                if (!slot.has_value() || slot->var_name.empty())
                {
                    return {};
                }
                if (slot->owner_key.empty())
                {
                    return slot->var_name;
                }
                return encode_field_slot(slot->owner_key, slot->var_name);
            }

            /**
             * @brief 类型拼写是否是可调用槽载体（顶层标准函数包装、函数
             *        指针形态或 lambda 闭包类型）。
             *
             * @internal 只认顶层形态：模板尖括号深度之外的指针声明符、
             *           顶层类模板主名为标准函数包装，以及
             *           "(lambda at …)" 形状的闭包类型（闭包经拷贝/移动
             *           构造或恒等包装落入函数包装路径时靠此形状放行）；
             *           容器等外层模板不命中。
             */
            [[nodiscard]]
            static auto callable_type_spelling(std::string_view spelling)
                -> bool;

            /** @brief 游标表达式/声明的类型是否为可调用槽载体。 */
            [[nodiscard]]
            static auto is_callable_type(const CXCursor& c) -> bool;

            /**
             * @brief 赋值类操作 RHS 的传播值三件套。
             *
             * @internal target_key 是直接函数目标键；为空时 related_var
             *           是按目标槽域编码的槽引用，related_key 是返回槽描述
             *           符，三者至少一项非空才有传播价值。
             */
            struct FlowValue
            {
                std::string target_key;
                std::string related_var;
                std::string related_key;

                [[nodiscard]]
                auto empty() const -> bool
                {
                    return target_key.empty() && related_var.empty()
                           && related_key.empty();
                }

                /**
                 * @brief 传播值落到类型线索：目标键非空进 type_keys，否则
                 *        写槽引用与返回槽描述符（赋值类发射共用同一分支）。
                 */
                void apply_to(TypeHintRec& hint) const
                {
                    if (!target_key.empty())
                    {
                        hint.type_keys = {target_key};
                    }
                    else
                    {
                        hint.related_var = related_var;
                        hint.related_key = related_key;
                    }
                }
            };

            /**
             * @brief 计算赋值/初始化/返回表达式的传播值三件套。
             *
             * @internal 直接函数目标键优先；无目标时取归一表达式的槽引用
             *           （按目标槽域编码）与返回槽描述符。
             */
            [[nodiscard]]
            auto flow_value_of(
                const CXCursor&  raw,
                std::string_view dest_owner,
                std::string_view fn_key) -> FlowValue;

            /** @brief 赋值/operator= LHS 的目标槽。 */
            struct FlowDestination
            {
                std::string owner_key;
                std::string var_name;
                bool        is_field = false;
                bool        is_elem = false;
            };

            /** @brief 解析赋值 LHS 的目标槽（字段、局部、全局、容器元素）。 */
            [[nodiscard]]
            auto flow_destination_of(
                const CXCursor&  lhs,
                std::string_view fn_key) -> FlowDestination;

            /**
             * @brief 指针式壳构造穿透的 pointee 实参；不适格为空游标。
             *
             * @internal 单一判据（is_pointer_shell_class）+ 构造恰一个 T* 形参
             * （single_tp_pointer_param，pattern 语境）双闸；实参按位对齐取回。
             * 穿透 = 把该实参交给 hint_from_expr 递归，证据级别随实参形态保级。
             */
            [[nodiscard]]
            auto shell_pointee_argument(
                const CXCursor& expr,
                const CXCursor& ctor) -> CXCursor
            {
                const CXCursor cls = pattern_class_of(ctor);
                if (cg::clang::is_null(cls) || !is_pointer_shell_cached(cls))
                {
                    return CXCursor{};
                }
                const int pos =
                    single_tp_pointer_param(pattern_function_of(ctor), cls);
                if (pos < 0)
                {
                    return CXCursor{};
                }
                const std::vector<CXCursor> args = ctor_arguments(expr, ctor);
                return pos < static_cast<int>(args.size()) ? args[pos]
                                                           : CXCursor{};
            }

            /**
             * @brief 断链 5 判据：静态方法壳工厂调用的 pointee 实参；不适格空。
             *
             * @internal 五闸全 AST 形态（零名字）：①被调是静态 CXXMethod（构造
             *           走构造穿透既有路径；free
             * 函数工厂的所属类经语义父非记录出
             *           局，非静态成员返回壳不具工厂语义拒）；②所属 pattern 类
             *           是指针式壳（is_pointer_shell_class 单一判据，非模板壳与
             *           无 operator-> 类出局）；③恰一个 T* 形参位
             *           （single_tp_pointer_param，pattern 语境——多 T* 位无法
             *           证明唯一 pointee 槽、值形参非指针均拒）；④返回 own 模板
             *           形参壳：返回类型声明经 specialized_template
             * 归一到主模板 后与 pattern
             * 类同一实体（判定锚点必须在调用点实例方法 上取返回类型——pattern
             * 声明语境的返回类型会退化为当前
             *           实例化记录而误拒；返回标量/异类记录天然出局）；⑤实参按
             *           位对齐：跳过首子函数引用与类型引用（与 ctor_arguments
             *           同一防御——首子函数引用的引用目标即本方法、usr 相同被
             *           跳过）后取第 pos 个实参。穿透语义与构造穿透同款：T*
             * 位实参 即 pointee 直接证据，级别随实参形态保级（new 保持
             *           DirectNew High）。
             */
            [[nodiscard]]
            auto shell_factory_pointee_argument(
                const CXCursor& expr,
                const CXCursor& ref) -> CXCursor;

            /**
             * @brief 壳静态方法形状闸（断链 5 的阻断面）。
             *
             * @internal 被调是静态 CXXMethod 且所属 pattern 类是指针式壳——工厂
             *           判据细节（恰一 T* 位/返回 own 壳）不过时，值槽落点仍是
             *           壳槽（pointee 语义），"按值返回记录"兜底与函数体返回值
             *           追源都可能把壳类型灌进壳槽，整档不发（宁漏勿猜，与
             *           构造穿透版的壳阻断同款）；非模板壳、free
             * 函数与界外静态方 法不属本闸（既有路径照走）。
             */
            [[nodiscard]]
            auto is_shell_static_factory_shape(const CXCursor& ref) -> bool
            {
                if (cg::clang::is_null(ref)
                    || cg::clang::kind(ref) != CXCursor_CXXMethod
                    || !cg::clang::is_static_method(ref))
                {
                    return false;
                }
                const CXCursor cls = pattern_class_of(ref);
                return !cg::clang::is_null(cls) && is_pointer_shell_cached(cls);
            }

            /** @brief 壳类型闸：表达式/声明的类型记录 pattern 是指针式壳。 */
            [[nodiscard]]
            auto typed_pointer_shell(const CXCursor& c) -> bool
            {
                const CXCursor inst = cg::clang::type_declaration(c);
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
                return is_pointer_shell_cached(pattern);
            }

            /**
             * @brief
             * 有名被调表达式（字段函数指针/全局函数指针变量）的锚点解析。
             *
             * @internal MemberRefExpr：槽消费需要字段所属记录（Task）作
             *           owner——与 describe_receiver 的 MemberRefExpr 分支同一
             *           来源（FieldDecl 语义父）；被调表达式是字段而非形参，
             *           callee 清空防下方 DeclRef 形参判定误触发。DeclRefExpr：
             *           被调是全局函数指针/MPtr 变量时槽在
             *           variable||name|file 全局域，owner 记入
             *           receiver_owner_key（消费侧优先它）；局部变量维持函数域
             *           （caller_key）。
             */
            void resolve_named_callee(CallSiteRec& rec, CXCursor& callee)
            {
                if (cg::clang::kind(callee) == CXCursor_MemberRefExpr)
                {
                    rec.callee_expr = cg::clang::spelling(callee);
                    const CXCursor field = cg::clang::referenced(callee);
                    if (!cg::clang::is_null(field)
                        && cg::clang::kind(field) == CXCursor_FieldDecl)
                    {
                        rec.receiver_owner_key = record_key_of_decl(
                            cg::clang::semantic_parent(field));
                    }
                    const std::vector<CXCursor> mk = direct_children(callee);
                    if (!mk.empty())
                    {
                        callee = unwrap_expr(mk.front());
                    }
                    callee = CXCursor{};
                }
                else if (cg::clang::kind(callee) == CXCursor_DeclRefExpr)
                {
                    rec.callee_expr = cg::clang::spelling(callee);
                    const std::string gk_callee = resolve_slot_owner(callee);
                    if (!gk_callee.empty())
                    {
                        rec.receiver_owner_key = gk_callee;
                    }
                }
            }

            /**
             * @brief 件一 def：界外体内 `param->fnfield = <函数目标>` 的
             *        字段槽登记（host="fld#"+FieldDecl USR，见 collect_param_
             *        invokes 的 @internal 注释）。
             *
             * @internal 接收者限定为形参（base 剥壳后 DeclRef→ParmDecl）——
             * 局部变量接收者的字段链不可靠，宁漏勿猜。RHS 经 function_target_
             * key 提取（lambda 无界外守卫直接编码；界外普通函数目标会被守卫
             * 拒收——其库内无符号，连边也无 SymId，属正确降级）。
             */
            void ext_field_def(
                const CXCursor&                 node,
                const cg::util::StringMap<int>& params,
                const std::string&              entry_caller);

            /**
             * @brief 件一 use：界外体内 `param->fnfield(...)` 的调用点登记
             *        （invoke + "接收者形参槽=字段槽" 占位转发）。返回 true
             *        表示按字段调用处理完毕（不再走 base 剥壳的 DeclRef
             * 路径）。
             */
            [[nodiscard]]
            bool ext_field_use(
                const CXCursor&                 call,
                const CXCursor&                 callee,
                const std::string&              host_usr,
                const cg::util::StringMap<int>& params);

            /**
             * @brief 透传包装登记：类模板命中透传 getter 判据时登记
             *        wrapper/getter/实参下标（消费侧透传闸挂接，本登记
             *        零消费）。
             */
            void passthrough_wrapper_decl(const CXCursor& cls);
        };

        auto WalkerTypes::is_outparam_wrapper_class(const CXCursor& cls)
            -> std::optional<OutparamWrapper>
        {
            if (cg::clang::kind(cls) != CXCursor_ClassTemplate)
            {
                return std::nullopt;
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
                return std::nullopt;
            }
            struct FieldShape
            {
                int      index;
                CXCursor decl;
            };
            struct WritebackShape
            {
                int      index;
                CXCursor decl;
            };
            std::vector<OutparamCtorBinding> bindings;
            std::vector<FieldShape>          fields;
            std::vector<WritebackShape>      writebacks;
            for_each_child(
                cls,
                [&](const CXCursor& ch)
                {
                    const CXCursorKind k = cg::clang::kind(ch);
                    if (k == CXCursor_FieldDecl)
                    {
                        const int i = tp_index_of_pointee(ch, 2, own_count);
                        if (i >= 0)
                        {
                            fields.push_back({i, ch});
                        }
                        return;
                    }
                    if (k == CXCursor_Constructor)
                    {
                        bindings.append_range(ctor_tp_bindings(ch, own_count));
                        return;
                    }
                    if (k == CXCursor_CXXMethod
                        && !cg::clang::is_static_method(ch))
                    {
                        if (const auto i = writeback_tp_index(ch, own_count))
                        {
                            writebacks.push_back({*i, ch});
                        }
                    }
                });
            if (bindings.size() != 1)
            {
                return std::nullopt; // 无绑定，或多 T** 绑定形参：no-op
            }
            const OutparamCtorBinding bind = bindings.front();
            const auto                field_matches = [&](const FieldShape& f)
            { return f.index == bind.index; };
            // 存储字段唯一性：index 匹配的 dp 字段候选必须恰 1
            // 个。双候选时首 个匹配选法无法证明构造绑定的就是它（构造绑
            // slot_ 写 other_，机械过四条判据但绑定槽从未被写）——与 binds>1
            // 对称 的宁漏勿误，整类 no-op。
            if (std::ranges::count_if(fields, field_matches) != 1)
            {
                return std::nullopt; // 无字段，或多 dp 字段候选
            }
            const auto field = std::ranges::find_if(fields, field_matches);
            const auto writeback = std::ranges::find_if(
                writebacks,
                [&](const WritebackShape& w)
                {
                    return w.index == bind.index
                           && writes_through_deref(w.decl, field->decl);
                });
            if (writeback == writebacks.end())
            {
                return std::nullopt; // 无写回方法，或写回证明不过
            }
            OutparamWrapper out;
            out.template_index = bind.index;
            out.ctor_param_pos = bind.pos;
            out.field = cg::clang::spelling(field->decl);
            out.writeback = cg::clang::spelling(writeback->decl);
            return out;
        }

        auto WalkerTypes::expr_type_keys(const CXCursor& e)
            -> std::vector<std::string>
        {
            const CXCursor unwrapped = unwrap_expr(e);
            if (cg::clang::kind(unwrapped) != cg::clang::kind(e))
            {
                return expr_type_keys(unwrapped);
            }
            const CXCursorKind       k = cg::clang::kind(e);
            std::vector<std::string> keys;
            switch (k)
            {
            case CXCursor_CXXNewExpr:
                push_type_key(
                    keys,
                    record_key_of_decl(cg::clang::pointee_declaration(e)));
                return keys;
            case CXCursor_InitListExpr:
                push_type_key(
                    keys,
                    record_key_of_decl(cg::clang::type_declaration(e)));
                return keys;
            case CXCursor_CXXStaticCastExpr:
            case CXCursor_CXXDynamicCastExpr:
            case CXCursor_CXXFunctionalCastExpr:
            case CXCursor_CXXConstCastExpr:
            case CXCursor_CXXReinterpretCastExpr:
            case CXCursor_CStyleCastExpr:
            {
                // 转型：先保留操作数自身的动态证据（上转型不得把 Derived
                // 缩窄成 Base）。操作数是值类型时目标类型就是新值类型；
                // 指针/引用转型绝不拿目标类型当动态证据——只有可证明的
                // 向下转型（目标记录派生自操作数静态记录）才保留 Low 目标。
                const CXCursor operand = cast_operand(e);
                if (!cg::clang::is_null(operand))
                {
                    for (const std::string& key : expr_type_keys(operand))
                    {
                        push_type_key(keys, key);
                    }
                }
                if (k == CXCursor_CStyleCastExpr)
                {
                    // C 风格转换此前不在 case 列表，整类表达式无证据（SWIG
                    // 形态诊断：SWIG 生成代码统一写
                    // `(Impl*)x`，站点评述全断）。 定义：与具名 cast
                    // 同享"先保留操作数证据"前半段； soundness 边界：C
                    // 风格语义是 static/reinterpret/const
                    // 的并集，目标类型语义不可证明，绝不能当动态证据补入
                    // ——连具名 cast 的"可证明向下转型 Low 目标"采纳也不给，
                    // 只增不减，误报方向安全。fallback 清单（漏收方向）：C
                    // 风格可证明 downcast 不产 Low 目标候选，需要目标证据
                    // 的站点应改用具名 cast。
                    return keys;
                }
                if (!keys.empty())
                {
                    return keys;
                }
                const bool pointer_cast =
                    !cg::clang::is_null(operand)
                    && (cg::clang::is_pointer_or_reference(operand)
                        || cg::clang::is_pointer_or_reference(e));
                if (pointer_cast)
                {
                    if (is_provable_downcast(e))
                    {
                        push_type_key(
                            keys,
                            record_key_of_decl(cg::clang::type_declaration(e)));
                    }
                    return keys;
                }
                push_type_key(
                    keys,
                    record_key_of_decl(cg::clang::type_declaration(e)));
                return keys;
            }
            case CXCursor_UnaryOperator:
            {
                const std::vector<std::string> toks =
                    cg::clang::token_spellings(e);
                if (toks.empty() || toks.front() != "&")
                {
                    return keys;
                }
                const std::vector<CXCursor> kids = direct_children(e);
                if (kids.empty())
                {
                    return keys;
                }
                const CXCursor operand = kids.front();
                if (cg::clang::kind(operand) != CXCursor_DeclRefExpr)
                {
                    return keys; // &*p、&ref、&arr[i] 只给静态类型
                }
                const CXCursor var = cg::clang::referenced(operand);
                if (cg::clang::is_null(var))
                {
                    return keys;
                }
                if (cg::clang::canonical_type_class(var)
                    == cg::clang::TypeClass::Record)
                {
                    push_type_key(
                        keys,
                        record_key_of_decl(cg::clang::type_declaration(var)));
                }
                return keys;
            }
            case CXCursor_DeclRefExpr:
            {
                const CXCursor var = cg::clang::referenced(e);
                if (cg::clang::is_null(var))
                {
                    return keys;
                }
                if (cg::clang::canonical_type_class(var)
                    == cg::clang::TypeClass::Record)
                {
                    push_type_key(
                        keys,
                        record_key_of_decl(cg::clang::type_declaration(var)));
                }
                return keys;
            }
            case CXCursor_ConditionalOperator:
            {
                const std::vector<CXCursor> kids = direct_children(e);
                for (std::size_t i = 1; i < kids.size(); ++i)
                {
                    for (const std::string& key : expr_type_keys(kids[i]))
                    {
                        push_type_key(keys, key);
                    }
                }
                return keys;
            }
            case CXCursor_CallExpr:
            {
                // 调用结果：只有按值返回记录时动态类型才是返回记录。指针/
                // 引用返回（含容器解引用 `operator*`/`operator[]`）只给静态
                // 类型——type_declaration 会剥指针，绝不能拿它当动态证据。
                const CXCursor ref = cg::clang::referenced(e);
                if (!cg::clang::is_null(ref))
                {
                    if (cg::clang::spelling(ref).starts_with("operator"))
                    {
                        return keys; // 运算符调用（容器遍历/智能指针包装）
                    }
                    if (cg::clang::result_is_pointer_or_reference(ref))
                    {
                        return keys;
                    }
                }
                else if (cg::clang::is_pointer_or_reference(e))
                {
                    return keys;
                }
                push_type_key(
                    keys,
                    record_key_of_decl(cg::clang::type_declaration(e)));
                return keys;
            }
            default:
                return keys;
            }
        }

        auto WalkerTypes::slot_ref_of(const CXCursor& e, const bool deref)
            -> std::optional<SlotRef>
        {
            CXCursor cur = strip_casts(e);
            if (cg::clang::kind(cur) == CXCursor_UnaryOperator)
            {
                const std::vector<std::string> toks =
                    cg::clang::token_spellings(cur);
                if (toks.empty()
                    || (toks.front() != "&" && toks.front() != "*"))
                {
                    return std::nullopt;
                }
                const std::vector<CXCursor> kids = direct_children(cur);
                if (kids.size() != 1)
                {
                    return std::nullopt;
                }
                if (toks.front() == "*"
                    && (!deref || !pointee_is_record(kids.front())))
                {
                    return std::nullopt;
                }
                cur = unwrap_expr(kids.front());
            }
            const CXCursorKind k = cg::clang::kind(cur);
            if (k == CXCursor_DeclRefExpr)
            {
                const CXCursor     var = cg::clang::referenced(cur);
                const CXCursorKind vk = cg::clang::kind(var);
                if (cg::clang::is_null(var)
                    || (vk != CXCursor_VarDecl && vk != CXCursor_ParmDecl))
                {
                    return std::nullopt; // 函数/枚举等非变量引用不是槽
                }
                if (cross_fn_body_decl(var))
                {
                    return std::nullopt;
                }
                return SlotRef{
                    .owner_key = {},
                    .var_name = cg::clang::spelling(var)};
            }
            if (k == CXCursor_MemberRefExpr)
            {
                const CXCursor field = cg::clang::referenced(cur);
                if (cg::clang::is_null(field)
                    || cg::clang::kind(field) != CXCursor_FieldDecl)
                {
                    return std::nullopt;
                }
                return SlotRef{
                    .owner_key =
                        record_key_of_decl(cg::clang::semantic_parent(field)),
                    .var_name = cg::clang::spelling(cur)};
            }
            return std::nullopt;
        }

        auto WalkerTypes::callable_type_spelling(std::string_view spelling)
            -> bool
        {
            while (!spelling.empty() && spelling.front() == ' ')
            {
                spelling.remove_prefix(1);
            }
            if (spelling.starts_with("const "))
            {
                spelling.remove_prefix(6);
            }
            while (!spelling.empty()
                   && (spelling.back() == ' ' || spelling.back() == '&'))
            {
                spelling.remove_suffix(1);
            }
            if (spelling.empty())
            {
                return false;
            }
            // lambda 闭包类型（拼写形如 "(lambda at 文件:行:列)"）按可调用
            // 槽处理：闭包类型名拼写不出，经拷贝/移动构造或恒等包装落入
            // 函数包装与容器的路径靠此形状放行，槽证据才能继续下探到源
            // 变量。
            if (is_lambda_closure_type(spelling))
            {
                return true;
            }
            if (spelling.back() == '>')
            {
                const std::size_t lt = spelling.find('<');
                std::string_view  name = lt == std::string_view::npos
                                             ? std::string_view{}
                                             : spelling.substr(0, lt);
                while (!name.empty() && name.back() == ' ')
                {
                    name.remove_suffix(1);
                }
                const std::size_t      sep = name.rfind("::");
                const std::string_view leaf =
                    sep == std::string_view::npos ? name : name.substr(sep + 2);
                if (lt != std::string_view::npos && leaf == "function"
                    && (sep == std::string_view::npos
                        || name.substr(0, sep) == "std"
                        || name.substr(0, sep).starts_with("std::")))
                {
                    return true;
                }
            }
            int depth = 0;
            for (std::size_t i = 0; i < spelling.size(); ++i)
            {
                if (spelling[i] == '<')
                {
                    ++depth;
                    continue;
                }
                if (spelling[i] == '>' && depth > 0)
                {
                    --depth;
                    continue;
                }
                if (depth != 0 || spelling[i] != '(')
                {
                    continue;
                }
                const std::size_t close = spelling.find(')', i + 1);
                if (close == std::string_view::npos)
                {
                    return false;
                }
                const std::string_view inner =
                    spelling.substr(i + 1, close - i - 1);
                const std::size_t after =
                    spelling.find_first_not_of(' ', close + 1);
                if ((inner.find('*') != std::string_view::npos
                     || inner.find('&') != std::string_view::npos)
                    && after != std::string_view::npos
                    && spelling[after] == '(')
                {
                    return true;
                }
                i = close;
            }
            return false;
        }

        auto WalkerTypes::is_callable_type(const CXCursor& c) -> bool
        {
            if (cg::clang::canonical_type_class(c)
                == cg::clang::TypeClass::MemberPointer)
            {
                return false;
            }
            const std::string canonical = cg::clang::canonical_type_spelling(c);
            return callable_type_spelling(
                       canonical.empty() ? cg::clang::type_spelling(c)
                                         : canonical)
                   || (!canonical.empty()
                       && callable_type_spelling(cg::clang::type_spelling(c)));
        }

        auto WalkerTypes::flow_value_of(
            const CXCursor&  raw,
            std::string_view dest_owner,
            std::string_view fn_key) -> FlowValue
        {
            FlowValue value;
            value.target_key = function_target_key(raw);
            if (!value.target_key.empty())
            {
                return value;
            }
            const CXCursor core =
                peel_transparent_wrappers(raw, true, false, 6);
            if (cg::clang::is_null(core) || is_invalid_cursor(core))
            {
                return value;
            }
            const std::string rel = ref_var_name(core);
            if (!rel.empty())
            {
                if (rel.find('|') != std::string::npos
                    || rel.find(':') != std::string::npos)
                {
                    value.related_var = rel;
                }
                else if (
                    cg::clang::kind(core) == CXCursor_DeclRefExpr
                    && !resolve_slot_owner(core).empty())
                {
                    value.related_var =
                        encode_global_slot(resolve_slot_owner(core), rel);
                }
                else if (
                    !fn_key.empty() && !dest_owner.empty()
                    && dest_owner != fn_key)
                {
                    value.related_var = encode_fn_var_slot(fn_key, rel);
                }
                else
                {
                    value.related_var = rel;
                }
            }
            if (value.related_var.empty())
            {
                value.related_key = call_result_key(core);
            }
            return value;
        }

        auto WalkerTypes::flow_destination_of(
            const CXCursor&  lhs,
            std::string_view fn_key) -> FlowDestination
        {
            const CXCursor    core = unwrap_expr(strip_casts(lhs));
            const FieldTarget field = field_target_of(core);
            if (!field.name.empty() && !field.owner_key.empty())
            {
                return {
                    .owner_key = field.owner_key,
                    .var_name = field.name,
                    .is_field = true};
            }
            const CXCursorKind lk = cg::clang::kind(core);
            CXCursor           base{};
            if (lk == CXCursor_ArraySubscriptExpr
                || (lk == CXCursor_CallExpr
                    && cg::clang::kind(cg::clang::referenced(core))
                           == CXCursor_CXXMethod
                    && cg::clang::spelling(cg::clang::referenced(core))
                           == "operator[]"))
            {
                const std::vector<CXCursor> kids = direct_children(core);
                if (!kids.empty())
                {
                    base = unwrap_expr(kids.front());
                }
            }
            if (!cg::clang::is_null(base))
            {
                const auto slot = slot_ref_of(base);
                if (!slot.has_value() || slot->var_name.empty())
                {
                    return {};
                }
                const std::string owner = !slot->owner_key.empty()
                                              ? slot->owner_key
                                          : !resolve_slot_owner(base).empty()
                                              ? resolve_slot_owner(base)
                                              : std::string{fn_key};
                if (owner.empty()
                    || !elem_slot_registered(owner, slot->var_name))
                {
                    return {};
                }
                return {
                    .owner_key = owner,
                    .var_name = std::string{container_elem_slot_prefix}
                                + slot->var_name,
                    .is_elem = true};
            }
            if (lk != CXCursor_DeclRefExpr)
            {
                return {};
            }
            const auto slot = slot_ref_of(core);
            if (!slot.has_value() || slot->var_name.empty())
            {
                return {};
            }
            if (const std::string gk = resolve_slot_owner(core); !gk.empty())
            {
                return {.owner_key = gk, .var_name = slot->var_name};
            }
            if (fn_key.empty())
            {
                return {};
            }
            return {
                .owner_key = std::string{fn_key},
                .var_name = slot->var_name};
        }

        auto WalkerTypes::shell_factory_pointee_argument(
            const CXCursor& expr,
            const CXCursor& ref) -> CXCursor
        {
            if (cg::clang::kind(expr) != CXCursor_CallExpr
                || cg::clang::is_null(ref)
                || cg::clang::kind(ref) != CXCursor_CXXMethod
                || !cg::clang::is_static_method(ref))
            {
                return CXCursor{};
            }
            const CXCursor cls = pattern_class_of(ref);
            if (cg::clang::is_null(cls) || !is_pointer_shell_cached(cls))
            {
                return CXCursor{};
            }
            const int pos =
                single_tp_pointer_param(pattern_function_of(ref), cls);
            if (pos < 0)
            {
                return CXCursor{};
            }
            const CXCursor ret_decl = cg::clang::result_type_declaration(ref);
            if (cg::clang::is_null(ret_decl) || is_invalid_cursor(ret_decl))
            {
                return CXCursor{};
            }
            const CXCursor ret_pattern =
                cg::clang::specialized_template(ret_decl);
            if (cg::clang::is_null(ret_pattern)
                || !cg::clang::equal_cursors(ret_pattern, cls))
            {
                return CXCursor{};
            }
            const std::vector<CXCursor> args = ctor_arguments(expr, ref);
            return pos < static_cast<int>(args.size()) ? args[pos] : CXCursor{};
        }

        void WalkerTypes::ext_field_def(
            const CXCursor&                 node,
            const cg::util::StringMap<int>& params,
            const std::string&              entry_caller)
        {
            const std::vector<CXCursor> kids = direct_children(node);
            if (kids.size() != 2)
            {
                return;
            }
            if (cg::clang::binary_opcode(node) != CX_BO_Assign)
            {
                return;
            }
            const CXCursor lhs = unwrap_expr(kids.front());
            if (cg::clang::kind(lhs) != CXCursor_MemberRefExpr)
            {
                return;
            }
            const CXCursor fld = cg::clang::referenced(lhs);
            if (cg::clang::kind(fld) != CXCursor_FieldDecl)
            {
                return;
            }
            const std::vector<CXCursor> mk = direct_children(lhs);
            if (mk.empty())
            {
                return;
            }
            const CXCursor base = unwrap_expr(mk.front());
            if (cg::clang::kind(base) != CXCursor_DeclRefExpr
                || cg::clang::kind(cg::clang::referenced(base))
                       != CXCursor_ParmDecl)
            {
                return;
            }
            if (params.find(cg::clang::spelling(cg::clang::referenced(base)))
                == params.end())
            {
                return;
            }
            const std::string fld_usr = cg::clang::usr(fld);
            if (fld_usr.empty())
            {
                return;
            }
            const std::string target = function_target_key(kids.back(), true);
            if (target.empty())
            {
                return; // RHS 非函数目标/界外普通函数——宁漏勿猜
            }
            const cg::clang::SourceLocation loc = cg::clang::location(node);
            const std::string               site_file = norm(loc);
            const int site_line = static_cast<int>(loc.line);
            const int site_col = static_cast<int>(loc.column);
            out.external_param_args.push_back(
                {.host_usr = std::format("fld#{}", fld_usr),
                 .param_index = 0,
                 .caller_key = entry_caller,
                 .target_key = target,
                 .file = site_file,
                 .line = site_line,
                 .col = site_col});
            if (++ext_invoke_count_ > EXT_INVOKE_BUDGET)
            {
                ext_invoke_capped_ = true;
                out.ext_invoke_capped = true;
            }
        }

        bool WalkerTypes::ext_field_use(
            const CXCursor&                 call,
            const CXCursor&                 callee,
            const std::string&              host_usr,
            const cg::util::StringMap<int>& params)
        {
            const CXCursor fld = cg::clang::referenced(callee);
            if (cg::clang::kind(fld) != CXCursor_FieldDecl)
            {
                return false; // 普通成员函数调用（CXXMethod）——原路径
            }
            const std::vector<CXCursor> mk = direct_children(callee);
            if (mk.empty())
            {
                return true; // 字段引用但无 base——吞掉（非可采形态）
            }
            const CXCursor base = unwrap_expr(mk.front());
            if (cg::clang::kind(base) != CXCursor_DeclRefExpr
                || cg::clang::kind(cg::clang::referenced(base))
                       != CXCursor_ParmDecl)
            {
                return true; // 接收者非形参（局部变量/链式）——宁漏勿猜
            }
            const auto it =
                params.find(cg::clang::spelling(cg::clang::referenced(base)));
            if (it == params.end())
            {
                return true;
            }
            const std::string fld_usr = cg::clang::usr(fld);
            if (fld_usr.empty())
            {
                return true;
            }
            const cg::clang::SourceLocation loc = cg::clang::location(call);
            const std::string               site_file = norm(loc);
            const int site_line = static_cast<int>(loc.line);
            const int site_col = static_cast<int>(loc.column);
            out.external_invokes.push_back(
                {.host_usr = host_usr,
                 .param_index = it->second,
                 .file = site_file,
                 .line = site_line,
                 .col = site_col});
            out.external_param_args.push_back(
                {.host_usr = host_usr,
                 .param_index = it->second,
                 .caller_key = {},
                 .target_key = std::format("ext#fld#{}#0", fld_usr),
                 .file = site_file,
                 .line = site_line,
                 .col = site_col});
            if (++ext_invoke_count_ > EXT_INVOKE_BUDGET)
            {
                ext_invoke_capped_ = true;
                out.ext_invoke_capped = true;
            }
            return true;
        }

        void WalkerTypes::passthrough_wrapper_decl(const CXCursor& cls)
        {
            const std::string file = norm(cg::clang::location(cls));
            if (!under_roots(file, opt))
            {
                return;
            }
            if (!opt.generated_root.empty()
                && file.starts_with(opt.generated_root))
            {
                return;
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
                return;
            }
            const std::string wrapper_key =
                make_record_key(scope_of(cls), cg::clang::spelling(cls), file);
            for_each_child(
                cls,
                [&](const CXCursor& ch)
                {
                    if (cg::clang::kind(ch) != CXCursor_CXXMethod)
                    {
                        return;
                    }
                    const int arg = is_passthrough_getter(ch, own_count);
                    if (arg < 0)
                    {
                        return;
                    }
                    const cg::clang::SourceLocation loc =
                        cg::clang::location(ch);
                    const std::string mfile = norm(loc);
                    const std::string getter_key = function_key_of(ch, mfile);
                    if (!passthrough_seen_.insert(getter_key).second)
                    {
                        return;
                    }
                    out.passthrough_wrappers.push_back(
                        {.wrapper_key = wrapper_key,
                         .getter_key = getter_key,
                         .getter_name = cg::clang::spelling(ch),
                         .file = mfile,
                         .line = static_cast<int>(loc.line),
                         .arg_index = arg});
                });
        }

    } // namespace collect_detail

} // namespace cg::analysis
