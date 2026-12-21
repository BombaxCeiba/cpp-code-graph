/**
 * @module cg.analysis.collect.evidence
 *
 * @brief 走查器继承链的回调形参证据层：识别当前函数形参被存储（写入字段、
 *        构造函数初始化列表、容器、全局槽、结构体成员、聚合构造或 lambda
 *        捕获）与被转交（作为实参传给其它调用）的站点。类 WalkerEvidence
 *        继承 WalkerHint。
 */
export module cg.analysis.collect.evidence;

import std;
import cg.util;
import cg.clang.capi.model;
import cg.clang.capi.cursor;
import cg.clang.capi.type;
import cg.clang.capi.instwalk;
import cg.analysis.model;
import cg.analysis.collect.common;
import cg.analysis.collect.hint;

export namespace cg::analysis
{

    namespace collect_detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct WalkerEvidence : public WalkerHint
        {
            using WalkerHint::WalkerHint;

            /** @brief 形参声明的可调用性形状分类。 */
            enum class ParamShape : std::uint8_t
            {
                Other,     ///< 非可调用、非模板依赖类型
                Callable,  ///< 函数指针、函数引用或标准函数包装类型
                Dependent, ///< 模板类型形参或依赖类型
            };

            /**
             * @brief 当前函数的形参证据作用域。
             *
             * @internal owner_key 是证据归属函数键；inst_usr 是当前证据所属
             *           的函数实例编号，非模板函数与模板模式体为空串；
             *           ref_params 是当前遍历语境里实际被 DeclRefExpr 引用的
             *           形参声明（模板实例体内为实例化声明的形参）；
             *           type_params 是分类用的主模板形参声明（实例化体用主
             *           模板形参判模板依赖类别）；instance_body 标记当前语境
             *           是模板实例体，此时实例形参已是具体类型，具体类型不是
             *           可调用槽载体时不再沿用主模板形参的依赖猜测。
             */
            struct EvidenceScope
            {
                std::string           owner_key;
                std::string           inst_usr;
                std::vector<CXCursor> ref_params;
                std::vector<CXCursor> type_params;
                bool                  instance_body = false;
                /** @brief 当前函数或实例函数的定义游标，用于不求值上下文判定。
                 */
                CXCursor fn{};
                /** @brief 当前是未实例化模板体：依赖接收者或依赖被调的
                 *        转交留给实例体再判，避免先占住条目内的证据主键；
                 *        显式可调用形参的其余未解析转交照常记录。 */
                bool template_pattern = false;
            };

            /** @brief 函数游标是否构造函数（含以函数模板游标暴露的构造模板）。
             */
            [[nodiscard]]
            static auto is_ctor_function(const CXCursor& fn) -> bool;

            /**
             * @brief 进入函数体证据作用域，返回进入前的快照供离开时恢复。
             */
            [[nodiscard]]
            auto enter_function_evidence_scope(
                const std::string& owner_key,
                const CXCursor&    fn) -> EvidenceScope;

            /**
             * @brief 进入模板实例体证据作用域（主模板键、实例编号与实例形参
             *        映射）。
             */
            void enter_instance_evidence_scope(
                const std::string& owner_key,
                const CXCursor&    inst_def,
                const CXCursor&    primary_def,
                std::string_view   inst_usr);

            /** @brief 当前证据作用域快照。 */
            [[nodiscard]]
            auto evidence_scope_snapshot() const -> EvidenceScope
            {
                return scope_;
            }

            /** @brief 恢复先前保存的证据作用域。 */
            void restore_evidence_scope(EvidenceScope prev)
            {
                scope_ = std::move(prev);
            }

            /**
             * @brief 调用表达式的形参行为检测入口（普通调用、构造调用与
             *        运算符调用均经此处）。
             */
            void record_call_evidence(const CXCursor& call);

            /**
             * @brief 调用表达式是否为标准容器写集方法调用；是则返回被调
             *        方法名，否则返回空串。
             */
            [[nodiscard]]
            auto container_write_method_name(const CXCursor& call)
                -> std::string;

            /**
             * @brief 二元赋值语句的形参存储检测（字段、全局槽与持久容器）。
             */
            void record_binary_assign_storage(
                const CXCursor&              c,
                const std::vector<CXCursor>& kids);

            /**
             * @brief 构造函数初始化列表的形参存储检测。
             */
            void record_ctor_init_storage(const CXCursor& init);

            /**
             * @brief 聚合初始化列表的形参存储检测（结构体成员/聚合构造）。
             */
            void record_aggregate_storage(const CXCursor& init_list);

        private:
            EvidenceScope scope_;

            /** @brief 已记录证据观测的完整身份集合（同一条观测只记一次）。 */
            cg::util::StringSet seen_evidence_;

            [[nodiscard]]
            static auto param_shape(const CXCursor& param) -> ParamShape;

            [[nodiscard]]
            auto param_ordinal_of(const CXCursor& decl) const -> int;

            [[nodiscard]]
            auto shape_of_ordinal(int ordinal) const -> ParamShape;

            /**
             * @brief 证据观测的完整去重键（属主、来源实例、形参位、种类、站点
             *        坐标、转交目标键、目标形参位与目标实例）。
             */
            [[nodiscard]]
            static auto evidence_key(
                std::string_view  owner_key,
                std::string_view  inst_usr,
                int               param_index,
                CallbackParamMode mode,
                std::string_view  file,
                int               line,
                int               col,
                std::string_view  related_key,
                int               related_param,
                std::string_view  related_inst_usr) -> std::string
            {
                return std::format(
                    "{}|{}|{}|{}|{}|{}|{}|{}|{}|{}",
                    owner_key,
                    inst_usr,
                    param_index,
                    static_cast<int>(mode),
                    file,
                    line,
                    col,
                    related_key,
                    related_param,
                    related_inst_usr);
            }

            /** @brief 站点是否位于当前函数的不求值上下文。 */
            [[nodiscard]]
            auto unevaluated_site(const CXCursor& site) const -> bool;

            [[nodiscard]]
            auto bare_expression(const CXCursor& expr) const -> CXCursor;

            [[nodiscard]]
            static auto call_operands_without_callee(
                const CXCursor& call,
                const CXCursor& op) -> std::vector<CXCursor>;

            [[nodiscard]]
            static auto normal_call_arguments(const CXCursor& call)
                -> std::vector<CXCursor>;

            [[nodiscard]]
            static auto function_param_decls(const CXCursor& fn)
                -> std::vector<CXCursor>;

            [[nodiscard]]
            auto dissolve_wrappers(const CXCursor& expr) -> CXCursor;

            [[nodiscard]]
            auto direct_param_ordinals(const CXCursor& expr)
                -> std::vector<int>;

            [[nodiscard]]
            auto lambda_cursor_of(const CXCursor& expr) -> CXCursor;

            [[nodiscard]]
            auto collect_lambda_param_ordinals(const CXCursor& node)
                -> std::vector<int>;

            [[nodiscard]]
            auto lambda_capture_ordinals(const CXCursor& lambda)
                -> std::vector<int>;

            [[nodiscard]]
            auto resolve_target_key(const CXCursor& call, const CXCursor& ref)
                -> ResolvedTarget;

            /** @brief 构造游标是否为拷贝或移动构造的形状（恰一个对本类
             *        引用的形参）。 */
            [[nodiscard]]
            static auto is_own_class_reference_param_ctor(const CXCursor& ctor)
                -> bool;

            [[nodiscard]]
            auto is_persistent_slot_expr(const CXCursor& expr) -> bool;

            [[nodiscard]]
            auto is_persistent_destination(const CXCursor& expr) -> bool;

            void record_container_write_call(const CXCursor& call);

            void emit_evidence(
                int               param_index,
                CallbackParamMode mode,
                const CXCursor&   site,
                std::string_view  related_key,
                int               related_param,
                std::string_view  related_inst_usr);

            /** @brief 对形参位集合里形状非 Other 的位逐一记存储证据。 */
            void emit_stored_ordinals(
                const std::vector<int>& ordinals,
                const CXCursor&         site);

            void emit_stored_for_expression(
                const CXCursor& expr,
                const CXCursor& site);

            void record_storage_value(
                const CXCursor& value,
                const CXCursor& site);

            void record_lambda_capture(const CXCursor& lambda);

            void record_callee_evidence(const CXCursor& call);

            void record_argument_evidence(
                const CXCursor&       arg,
                int                   ordinal,
                const CXCursor&       call,
                const ResolvedTarget& target,
                bool                  dependency_blocked);
        };

        auto WalkerEvidence::param_shape(const CXCursor& param) -> ParamShape
        {
            if (is_callable_type(param))
            {
                return ParamShape::Callable;
            }
            const cg::clang::TypeClass cls =
                cg::clang::canonical_type_class(param);
            if (cursor_type_is_dependent(param)
                || cls == cg::clang::TypeClass::Dependent
                || cls == cg::clang::TypeClass::Auto)
            {
                return ParamShape::Dependent;
            }
            return ParamShape::Other;
        }

        auto WalkerEvidence::param_ordinal_of(const CXCursor& decl) const -> int
        {
            if (cg::clang::is_null(decl)
                || cg::clang::kind(decl) != CXCursor_ParmDecl)
            {
                return -1;
            }
            for (std::size_t i = 0; i < scope_.ref_params.size(); ++i)
            {
                if (cg::clang::equal_cursors(scope_.ref_params[i], decl))
                {
                    return static_cast<int>(i);
                }
            }
            const std::string decl_usr = cg::clang::usr(decl);
            if (decl_usr.empty())
            {
                return -1;
            }
            for (std::size_t i = 0; i < scope_.ref_params.size(); ++i)
            {
                if (cg::clang::usr(scope_.ref_params[i]) == decl_usr)
                {
                    return static_cast<int>(i);
                }
            }
            return -1;
        }

        auto WalkerEvidence::shape_of_ordinal(const int ordinal) const
            -> ParamShape
        {
            if (ordinal < 0
                || static_cast<std::size_t>(ordinal)
                       >= scope_.type_params.size())
            {
                return ParamShape::Other;
            }
            const ParamShape primary = param_shape(scope_.type_params[ordinal]);
            if (primary == ParamShape::Other || !scope_.instance_body
                || static_cast<std::size_t>(ordinal)
                       >= scope_.ref_params.size())
            {
                return primary;
            }
            // 实例体里形参类型已落成具体类型：具体类型不是可调用槽载体时，
            // 主模板形参的依赖猜测不再作数（非可调用形参按值或移动转交
            // 不产生证据）。
            if (param_shape(scope_.ref_params[ordinal]) == ParamShape::Other)
            {
                return ParamShape::Other;
            }
            return primary;
        }

        auto WalkerEvidence::unevaluated_site(const CXCursor& site) const
            -> bool
        {
            if (cg::clang::is_null(scope_.fn) || cg::clang::is_null(site))
            {
                return false;
            }
            if (cg::clang::kind(scope_.fn) == CXCursor_FunctionTemplate
                && is_ctor_function(scope_.fn))
            {
                for (const CXCursor& ch : direct_children(scope_.fn))
                {
                    if (cg::clang::kind(ch) == CXCursor_CompoundStmt)
                    {
                        return is_unevaluated_call(ch, site);
                    }
                }
                return false;
            }
            return is_unevaluated_call(scope_.fn, site);
        }

        auto WalkerEvidence::is_ctor_function(const CXCursor& fn) -> bool
        {
            const CXCursorKind k = cg::clang::kind(fn);
            if (k == CXCursor_Constructor)
            {
                return true;
            }
            if (k != CXCursor_FunctionTemplate)
            {
                return false;
            }
            const CXCursor parent = cg::clang::semantic_parent(fn);
            if (cg::clang::is_null(parent) || is_invalid_cursor(parent))
            {
                return false;
            }
            if (!cg::clang::is_record_kind(cg::clang::kind(parent)))
            {
                return false;
            }
            const std::string name = cg::clang::spelling(fn);
            std::string_view  base{name};
            if (const std::size_t lt = name.find('<'); lt != std::string::npos)
            {
                base = std::string_view{name}.substr(0, lt);
            }
            while (!base.empty() && base.back() == ' ')
            {
                base.remove_suffix(1);
            }
            return base == cg::clang::spelling(parent);
        }

        auto WalkerEvidence::enter_function_evidence_scope(
            const std::string& owner_key,
            const CXCursor&    fn) -> EvidenceScope
        {
            EvidenceScope prev = std::move(scope_);
            scope_ = EvidenceScope{};
            scope_.owner_key = owner_key;
            scope_.fn = fn;
            scope_.ref_params = function_param_decls(fn);
            scope_.type_params = scope_.ref_params;
            const CXCursorKind fn_kind = cg::clang::kind(fn);
            if (fn_kind == CXCursor_FunctionTemplate)
            {
                scope_.template_pattern = true;
            }
            else
            {
                for (const CXCursor& ch : direct_children(fn))
                {
                    const CXCursorKind ck = cg::clang::kind(ch);
                    if (ck == CXCursor_TemplateTypeParameter
                        || ck == CXCursor_NonTypeTemplateParameter
                        || ck == CXCursor_TemplateTemplateParameter)
                    {
                        scope_.template_pattern = true;
                        break;
                    }
                }
            }
            CXCursor parent = cg::clang::semantic_parent(fn);
            for (int depth = 0;
                 !scope_.template_pattern && depth < 8
                 && !cg::clang::is_null(parent) && !is_invalid_cursor(parent);
                 ++depth)
            {
                const CXCursorKind pk = cg::clang::kind(parent);
                if (pk == CXCursor_FunctionTemplate
                    || pk == CXCursor_ClassTemplate
                    || pk == CXCursor_ClassTemplatePartialSpecialization)
                {
                    scope_.template_pattern = true;
                    break;
                }
                if (pk == CXCursor_TranslationUnit || pk == CXCursor_Namespace)
                {
                    break;
                }
                parent = cg::clang::semantic_parent(parent);
            }
            return prev;
        }

        void WalkerEvidence::enter_instance_evidence_scope(
            const std::string&     owner_key,
            const CXCursor&        inst_def,
            const CXCursor&        primary_def,
            const std::string_view inst_usr)
        {
            scope_ = EvidenceScope{};
            scope_.owner_key = owner_key;
            scope_.inst_usr = std::string{inst_usr};
            scope_.fn = inst_def;
            scope_.ref_params = function_param_decls(inst_def);
            scope_.type_params = function_param_decls(primary_def);
            scope_.instance_body = true;
        }

        auto WalkerEvidence::bare_expression(const CXCursor& expr) const
            -> CXCursor
        {
            return unwrap_expr(strip_casts(expr));
        }

        auto WalkerEvidence::call_operands_without_callee(
            const CXCursor& call,
            const CXCursor& op) -> std::vector<CXCursor>
        {
            std::vector<CXCursor> operands;
            for_each_child(
                call,
                [&](const CXCursor& kid)
                {
                    if (is_type_ref(kid))
                    {
                        return;
                    }
                    const CXCursor core = cg::clang::unwrap_expr(kid);
                    const CXCursor ref = cg::clang::referenced(core);
                    if (!cg::clang::is_null(op) && !cg::clang::is_null(ref)
                        && cg::clang::equal_cursors(ref, op))
                    {
                        return;
                    }
                    if (cg::clang::kind(core) == CXCursor_DeclRefExpr
                        && is_member_operator_ref(ref))
                    {
                        return;
                    }
                    operands.push_back(kid);
                });
            return operands;
        }

        auto WalkerEvidence::normal_call_arguments(const CXCursor& call)
            -> std::vector<CXCursor>
        {
            std::vector<CXCursor> args;
            bool                  skipped_callee = false;
            for_each_child(
                call,
                [&](const CXCursor& kid)
                {
                    if (is_type_ref(kid))
                    {
                        return;
                    }
                    if (!skipped_callee)
                    {
                        skipped_callee = true;
                        return;
                    }
                    args.push_back(kid);
                });
            return args;
        }

        auto WalkerEvidence::function_param_decls(const CXCursor& fn)
            -> std::vector<CXCursor>
        {
            std::vector<CXCursor> params = param_decls_of(fn);
            if (!params.empty()
                || cg::clang::kind(fn) != CXCursor_FunctionTemplate)
            {
                return params;
            }
            for (const CXCursor& ch : direct_children(fn))
            {
                const CXCursorKind ck = cg::clang::kind(ch);
                if (ck != CXCursor_FunctionDecl && ck != CXCursor_CXXMethod
                    && ck != CXCursor_Constructor)
                {
                    continue;
                }
                params = param_decls_of(ch);
                if (!params.empty())
                {
                    return params;
                }
            }
            return params;
        }

        auto WalkerEvidence::dissolve_wrappers(const CXCursor& expr) -> CXCursor
        {
            return peel_transparent_wrappers(expr, true, false, 12);
        }

        auto WalkerEvidence::direct_param_ordinals(const CXCursor& expr)
            -> std::vector<int>
        {
            std::vector<int> ordinals;
            if (scope_.ref_params.empty())
            {
                return ordinals;
            }
            const CXCursor cur = dissolve_wrappers(expr);
            if (cg::clang::is_null(cur) || is_invalid_cursor(cur)
                || cg::clang::kind(cur) != CXCursor_DeclRefExpr)
            {
                return ordinals;
            }
            const int ordinal = param_ordinal_of(cg::clang::referenced(cur));
            if (ordinal >= 0)
            {
                ordinals.push_back(ordinal);
            }
            return ordinals;
        }

        auto WalkerEvidence::lambda_cursor_of(const CXCursor& expr) -> CXCursor
        {
            const CXCursor cur = dissolve_wrappers(expr);
            if (!cg::clang::is_null(cur) && !is_invalid_cursor(cur)
                && cg::clang::kind(cur) == CXCursor_LambdaExpr)
            {
                return cur;
            }
            return {};
        }

        auto WalkerEvidence::collect_lambda_param_ordinals(const CXCursor& node)
            -> std::vector<int>
        {
            std::vector<int>   ordinals;
            const CXCursorKind k = cg::clang::kind(node);
            if (is_function_node_kind(k) || cg::clang::is_record_kind(k))
            {
                return ordinals; // 函数节点与记录节点是独立归属体，不并入
                                 // lambda 捕获
            }
            if (k == CXCursor_DeclRefExpr)
            {
                const int ordinal =
                    param_ordinal_of(cg::clang::referenced(node));
                if (ordinal >= 0)
                {
                    ordinals.push_back(ordinal);
                }
                return ordinals;
            }
            for_each_child(
                node,
                [&](const CXCursor& ch)
                {
                    std::vector<int> part = collect_lambda_param_ordinals(ch);
                    ordinals.insert(ordinals.end(), part.begin(), part.end());
                });
            return ordinals;
        }

        auto WalkerEvidence::lambda_capture_ordinals(const CXCursor& lambda)
            -> std::vector<int>
        {
            std::vector<int> ordinals;
            for (const CXCursor& ch : direct_children(lambda))
            {
                std::vector<int> part = collect_lambda_param_ordinals(ch);
                ordinals.insert(ordinals.end(), part.begin(), part.end());
            }
            std::ranges::sort(ordinals);
            ordinals.erase(
                std::unique(ordinals.begin(), ordinals.end()),
                ordinals.end());
            return ordinals;
        }

        auto WalkerEvidence::resolve_target_key(
            const CXCursor& call,
            const CXCursor& ref) -> ResolvedTarget
        {
            // 拷贝/移动构造的调用由按值传参或移动语义隐式制造（模板实例
            // 体里尤其多），其键不在库内符号表，一律不当可解析目标。
            if (is_own_class_reference_param_ctor(ref))
            {
                return {};
            }
            return resolve_function_target(ref, true, true, &call);
        }

        auto WalkerEvidence::is_own_class_reference_param_ctor(
            const CXCursor& ctor) -> bool
        {
            if (cg::clang::kind(ctor) != CXCursor_Constructor)
            {
                return false;
            }
            const CXCursor parent = cg::clang::semantic_parent(ctor);
            const std::vector<std::string> params =
                cg::clang::arg_type_spellings(ctor);
            if (params.size() != 1 || cg::clang::is_null(parent)
                || is_invalid_cursor(parent)
                || !cg::clang::is_record_kind(cg::clang::kind(parent)))
            {
                return false;
            }
            const std::string& sp = params.front();
            const std::string  cls = cg::clang::spelling(parent);
            // 隐式拷贝与移动构造的形参拼写恰是 "const 类名 &" 与
            // "类名 &&"；限定类名的更宽拼写不在此处硬凑，交给实例形参
            // 的具体类型判定兜住。
            return sp == "const " + cls + " &" || sp == cls + " &"
                   || sp == cls + " &&" || sp == "const " + cls + " &&";
        }

        auto WalkerEvidence::is_persistent_slot_expr(const CXCursor& expr)
            -> bool
        {
            const CXCursor core = bare_expression(expr);
            if (cg::clang::is_null(core) || is_invalid_cursor(core))
            {
                return false;
            }
            const CXCursorKind ck = cg::clang::kind(core);
            if (ck == CXCursor_ArraySubscriptExpr)
            {
                const std::vector<CXCursor> kids = direct_children(core);
                return !kids.empty() && is_persistent_slot_expr(kids.front());
            }
            if (ck == CXCursor_CallExpr)
            {
                const CXCursor ref = cg::clang::referenced(core);
                if (cg::clang::is_null(ref)
                    || cg::clang::kind(ref) != CXCursor_CXXMethod
                    || cg::clang::spelling(ref) != "operator[]")
                {
                    return false;
                }
                const std::vector<CXCursor> ops =
                    call_operands_without_callee(core, ref);
                return !ops.empty() && is_persistent_slot_expr(ops.front());
            }
            const auto slot = slot_ref_of(core);
            if (slot.has_value() && !slot->owner_key.empty())
            {
                return true;
            }
            if (ck != CXCursor_DeclRefExpr)
            {
                return false;
            }
            const CXCursor     decl = cg::clang::referenced(core);
            const CXCursorKind dk = cg::clang::kind(decl);
            if (dk == CXCursor_ParmDecl)
            {
                return true;
            }
            return !resolve_slot_owner(core).empty();
        }

        auto WalkerEvidence::is_persistent_destination(const CXCursor& expr)
            -> bool
        {
            const CXCursor core = bare_expression(expr);
            if (cg::clang::is_null(core) || is_invalid_cursor(core))
            {
                return false;
            }
            if (cg::clang::kind(core) == CXCursor_DeclRefExpr
                && cg::clang::kind(cg::clang::referenced(core))
                       == CXCursor_ParmDecl)
            {
                return false;
            }
            return is_persistent_slot_expr(core);
        }

        auto WalkerEvidence::container_write_method_name(const CXCursor& call)
            -> std::string
        {
            const std::vector<CXCursor> kids = direct_children(call);
            if (kids.empty())
            {
                return {};
            }
            const CXCursor callee = unwrap_expr(kids.front());
            if (cg::clang::kind(callee) != CXCursor_MemberRefExpr)
            {
                return {};
            }
            const std::string name = cg::clang::spelling(callee);
            if (std::ranges::find(CONTAINER_WRITES, name)
                == std::end(CONTAINER_WRITES))
            {
                return {};
            }
            bool           is_lib_container = false;
            const CXCursor raw_ref = cg::clang::referenced(call);
            if (!cg::clang::is_null(raw_ref)
                && cg::clang::kind(raw_ref) == CXCursor_CXXMethod)
            {
                const CXCursor parent = cg::clang::semantic_parent(raw_ref);
                if (!cg::clang::is_null(parent) && !is_invalid_cursor(parent))
                {
                    is_lib_container = is_std_container(parent);
                }
            }
            if (!is_lib_container)
            {
                const std::vector<CXCursor> member_kids =
                    direct_children(callee);
                is_lib_container = !member_kids.empty()
                                   && is_std_container(member_kids.front());
            }
            return is_lib_container ? name : std::string{};
        }

        void WalkerEvidence::record_container_write_call(const CXCursor& call)
        {
            const std::vector<CXCursor> kids = direct_children(call);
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
            if (member_kids.empty()
                || !is_persistent_slot_expr(member_kids.front()))
            {
                return;
            }
            for (std::size_t i = 1; i < kids.size(); ++i)
            {
                if (is_type_ref(kids[i]))
                {
                    continue;
                }
                record_storage_value(kids[i], call);
            }
        }

        void WalkerEvidence::emit_evidence(
            const int               param_index,
            const CallbackParamMode mode,
            const CXCursor&         site,
            const std::string_view  related_key,
            const int               related_param,
            const std::string_view  related_inst_usr)
        {
            if (scope_.owner_key.empty() || param_index < 0)
            {
                return;
            }
            const cg::clang::SourceLocation loc = cg::clang::location(site);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt) || loc.line == 0)
            {
                return;
            }
            const std::string identity = evidence_key(
                scope_.owner_key,
                scope_.inst_usr,
                param_index,
                mode,
                file,
                static_cast<int>(loc.line),
                static_cast<int>(loc.column),
                related_key,
                related_param,
                related_inst_usr);
            if (!seen_evidence_.insert(identity).second)
            {
                return; // 同一条观测的重复记录
            }
            out.callback_param_evidence.push_back(
                {.owner_key = scope_.owner_key,
                 .inst_usr = scope_.inst_usr,
                 .param_index = param_index,
                 .mode = mode,
                 .file = file,
                 .line = static_cast<int>(loc.line),
                 .col = static_cast<int>(loc.column),
                 .related_key = std::string{related_key},
                 .related_param = related_param,
                 .related_inst_usr = std::string{related_inst_usr}});
        }

        void WalkerEvidence::emit_stored_ordinals(
            const std::vector<int>& ordinals,
            const CXCursor&         site)
        {
            for (const int ordinal : ordinals)
            {
                if (shape_of_ordinal(ordinal) != ParamShape::Other)
                {
                    emit_evidence(
                        ordinal,
                        CallbackParamMode::Stored,
                        site,
                        {},
                        -1,
                        {});
                }
            }
        }

        void WalkerEvidence::emit_stored_for_expression(
            const CXCursor& expr,
            const CXCursor& site)
        {
            emit_stored_ordinals(direct_param_ordinals(expr), site);
        }

        void WalkerEvidence::record_storage_value(
            const CXCursor& value,
            const CXCursor& site)
        {
            emit_stored_for_expression(value, site);
            const CXCursor lambda = lambda_cursor_of(value);
            if (!cg::clang::is_null(lambda))
            {
                record_lambda_capture(lambda);
            }
        }

        void WalkerEvidence::record_lambda_capture(const CXCursor& lambda)
        {
            emit_stored_ordinals(lambda_capture_ordinals(lambda), lambda);
        }

        void WalkerEvidence::record_argument_evidence(
            const CXCursor&       arg,
            const int             ordinal,
            const CXCursor&       call,
            const ResolvedTarget& target,
            const bool            dependency_blocked)
        {
            const CXCursor lambda = lambda_cursor_of(arg);
            if (!cg::clang::is_null(lambda))
            {
                record_lambda_capture(lambda);
            }
            for (const int param_index : direct_param_ordinals(arg))
            {
                const ParamShape shape = shape_of_ordinal(param_index);
                if (shape == ParamShape::Other)
                {
                    continue;
                }
                if (!target.first.empty())
                {
                    emit_evidence(
                        param_index,
                        CallbackParamMode::Forwarded,
                        call,
                        target.first,
                        ordinal,
                        target.second);
                    continue;
                }
                if (dependency_blocked || shape != ParamShape::Callable)
                {
                    continue;
                }
                emit_evidence(
                    param_index,
                    CallbackParamMode::Forwarded,
                    call,
                    {},
                    -1,
                    {});
            }
        }

        void WalkerEvidence::record_callee_evidence(const CXCursor& call)
        {
            const CXCursor raw_ref = cg::clang::referenced(call);
            const bool     dependency_blocked =
                scope_.template_pattern
                && (receiver_type_is_dependent(call)
                    || (cg::clang::is_null(raw_ref)
                        && is_dependent_callee_ref(call)));
            if (is_member_operator_ref(raw_ref))
            {
                return;
            }
            if (!cg::clang::is_null(raw_ref)
                && cg::clang::kind(raw_ref) == CXCursor_Constructor
                && !cg::clang::is_null(
                    constructor_binding_operand(call, raw_ref)))
            {
                return;
            }
            if (!cg::clang::is_null(raw_ref))
            {
                const CXCursorKind rk = cg::clang::kind(raw_ref);
                if ((rk == CXCursor_FunctionDecl || rk == CXCursor_CXXMethod
                     || rk == CXCursor_FunctionTemplate)
                    && transparent_forwarder_param(raw_ref).has_value())
                {
                    return;
                }
            }
            std::vector<CXCursor> args;
            ResolvedTarget        target;
            if (!cg::clang::is_null(raw_ref)
                && cg::clang::kind(raw_ref) == CXCursor_Constructor)
            {
                args = ctor_arguments(call, raw_ref);
                if (!dependency_blocked)
                {
                    target = resolve_target_key(call, raw_ref);
                }
            }
            else
            {
                args = normal_call_arguments(call);
                const CXCursor callee = referenced_callable(call);
                if (!dependency_blocked && !cg::clang::is_null(callee))
                {
                    // 名字过滤仍走 referenced_callable；目标键解析用未折叠
                    // 的被调引用——显式特化（template<> 写法）的定义是独立
                    // 源码声明，折回主模板会丢掉特化自己的键，折叠与取键
                    // 的取舍统一交 resolve_function_target 判。
                    target = resolve_target_key(call, raw_ref);
                }
            }
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                record_argument_evidence(
                    args[i],
                    static_cast<int>(i),
                    call,
                    target,
                    dependency_blocked);
            }
        }

        void WalkerEvidence::record_call_evidence(const CXCursor& call)
        {
            if (scope_.owner_key.empty() || scope_.ref_params.empty()
                || unevaluated_site(call))
            {
                return;
            }
            const CXCursor raw_ref = cg::clang::referenced(call);
            if (!cg::clang::is_null(raw_ref)
                && cg::clang::kind(raw_ref) == CXCursor_CXXMethod)
            {
                const std::string name = cg::clang::spelling(raw_ref);
                if (name == "operator=")
                {
                    const std::vector<CXCursor> ops =
                        call_operands_without_callee(call, raw_ref);
                    if (ops.size() >= 2
                        && is_persistent_destination(ops.front()))
                    {
                        record_storage_value(ops.back(), call);
                    }
                    return;
                }
                if (is_member_operator_ref(raw_ref))
                {
                    return;
                }
            }
            if (!container_write_method_name(call).empty())
            {
                record_container_write_call(call);
                return;
            }
            record_callee_evidence(call);
        }

        void WalkerEvidence::record_binary_assign_storage(
            const CXCursor&              c,
            const std::vector<CXCursor>& kids)
        {
            if (kids.size() < 2 || unevaluated_site(c)
                || !is_persistent_destination(kids.front()))
            {
                return;
            }
            record_storage_value(kids[1], c);
        }

        void WalkerEvidence::record_ctor_init_storage(const CXCursor& init)
        {
            if (unevaluated_site(init))
            {
                return;
            }
            record_storage_value(init, init);
        }

        void WalkerEvidence::record_aggregate_storage(const CXCursor& init_list)
        {
            if (scope_.owner_key.empty() || scope_.ref_params.empty()
                || unevaluated_site(init_list))
            {
                return;
            }
            for_each_child(
                init_list,
                [&](const CXCursor& ch)
                {
                    if (is_type_ref(ch))
                    {
                        return;
                    }
                    const CXCursor core = dissolve_wrappers(ch);
                    if (cg::clang::kind(core) == CXCursor_InitListExpr)
                    {
                        return; // 子初始化列表由各自站点的检测处理
                    }
                    record_storage_value(ch, init_list);
                });
        }

    } // namespace collect_detail

} // namespace cg::analysis
