/**
 * @module cg.analysis.collect.base
 *
 * @brief 走查器继承链的链头。类 WalkerBase 放走查器的数据成员、嵌套类型、
 *        构造函数，以及被多层共用的小函数。
 */
export module cg.analysis.collect.base;

import std;
import cg.util;
import cg.clang.capi.model;
import cg.clang.capi.cursor;
import cg.clang.capi.type;
import cg.clang.capi.instwalk;
import cg.analysis.model;
import cg.analysis.collect.common;

export namespace cg::analysis
{

    namespace collect_detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct WalkerBase
        {
            const CollectOptions&            opt;
            cg::util::PathCaseCache&         case_cache;
            TuAnalysis                       out;
            cg::util::StringMap<std::string> path_cache_;
            cg::util::StringSet              hint_seen_;
            /** @brief 透传 getter 登记（getter_key）的 TU 内去重。 */
            cg::util::StringSet passthrough_seen_;
            /** @brief lambda 符号登记（key）的 TU 内去重。 */
            cg::util::StringSet lambda_seen_;
            /**
             * @brief 当前采集语境的函数体游标（lambda 跨域记名闸基准）。
             *
             * @internal lambda 体内语句按首版语义借用外层函数语境采集，本成员
             *           恒指向当前 visit 语境所属的函数体游标（进入函数体时设
             *           置、离开时还原，局部类方法等嵌套函数形不会串味）；命
             *           名空间级初始化递归时为空游标，闸失效（保持既有语义）。
             *           闸定义见 cross_fn_body_decl。
             */
            CXCursor host_fn_{};
            /**
             * @brief 单 TU 界外实例化体 invoke 采集计数（门控）。
             *
             * @internal 初始保守上限 2000/TU；超限停止采集并在 TuAnalysis 层
             *           留 truncated 标记（预算耗尽是可观测事实，不静默）。
             */
            std::size_t ext_invoke_count_ = 0;
            bool        ext_invoke_capped_ = false;
            /** @brief 已扫描的实例 host（TU
             * 内去重：同实例多调用点只扫体一次）。 */
            cg::util::StringSet ext_host_seen_;
            /** @brief
             * 主走查已发射的非依赖虚调用站点集合（caller|file|line|col）。 */
            cg::util::StringSet normal_virt_sites_;
            /** @brief
             * 模板实例虚调用站点的同点合并索引（caller|file|line|col）。 */
            cg::util::StringMap<std::size_t> proj_virt_site_of_;
            // 结构判据缓存（usr 键）：判据要遍历类成员/方法体，按唯一游标身份
            // 记一次结论；Walker 与 TU 同生命周期，天然按 TU 隔离。
            cg::util::StringMap<std::optional<OutparamWrapper>> wrapper_cache_;
            cg::util::StringMap<bool>                           shell_cache_;
            /** @brief 壳直属 T* 存储字段缓存（pattern usr -> 字段位）。 */
            cg::util::StringMap<std::optional<ShellTpField>> shell_field_cache_;
            cg::util::StringMap<std::optional<AddressofMethod>>
                addressof_cache_;
            /**
             * @brief 透明转发函数判据缓存（函数 usr -> 透明形参位）。
             *
             * @internal 判据要进函数体数 return 与 cast 形态，按唯一游标身份
             * 记一次结论（判据定义见 transparent_forwarder_param）；与其它
             * 判据缓存同生命周期（TU 内有效，标准库/项目助手每 TU 首次调用
             * 解析一次）。
             */
            cg::util::StringMap<std::optional<int>> forwarder_cache_;
            /**
             * @brief 透传壳 pointee 实参位缓存（主模板 usr -> 实参位）。
             *
             * @internal 判据要遍历主模板全部零参方法的返回 canonical，按唯一
             *           游标身份记一次结论（判据定义见 passthrough_pointee_
             *           index）；与其它结构判据缓存同生命周期（TU 内有效，
             *           标准库/项目壳每 TU 首次调用解析一次）。
             */
            cg::util::StringMap<std::optional<int>> passthrough_pointee_cache_;
            /** @brief 断链 4 体追源缓存（方法 usr -> 透传 getter 对象游标）。
             */
            cg::util::StringMap<CXCursor> plain_getter_cache_;
            /** @brief 函数内出参壳绑定表：(fn_key, 壳变量名) -> 出参槽。 */
            cg::util::StringMap<OutparamBinding> outparam_bindings_;
            /**
             * @brief 声明期容器元素槽登记表：(owner_key, 容器名)。
             *
             * @internal 容器元素槽闸门：写集/拷贝流/range-for
             * 链接行只在容器先于 使用点完成声明期元素登记后才发（同函数/同 TU
             * 内声明先于使用， C++ 语义保证；跨 TU 的字段声明不在本 TU 时
             * record key 为空、 登记失败、整链 no-op——宁漏勿误）。
             */
            cg::util::StringSet elem_slots_;

            /** @brief 赋值 LHS 指向的字段：字段名 + 声明该字段的记录 key。 */
            struct FieldTarget
            {
                std::string name;
                std::string owner_key;
            };

            /** @brief 传播边可解析的槽引用：变量名或"字段名+域"。 */
            struct SlotRef
            {
                /** @brief 字段槽的所属记录 key；空 = 所在函数域（调用方补
                 * fn_key）。 */
                std::string owner_key;
                std::string var_name;
            };

            /** @brief 接收者表达式抽取结果。 */
            struct ReceiverInfo
            {
                std::string name;
                bool        via_this = false;
                /** @brief 字段接收者的声明记录 key（`obj.field` 必需）。 */
                std::string              owner_key;
                std::vector<std::string> static_types;
            };

            /**
             * @brief 出参写回值实参的 pointee 证据（写回行补采的值源）。
             *
             * @internal 三形态：①壳工厂模板调用——模板实参直取（工厂体在
             *           另一 TU / 模板形参依赖时 #ret 恒空，调用点的具体实
             *           参才是可靠值源），pointee 位取壳直属 T* 字段的 own
             *           形参下标；②透传 getter/Detach 调用——接收者槽别名
             *           （返回值 = 接收者壳实例槽的 pointee）；③指向记录的
             *           一级指针变量/字段——related 边到源槽。record 字段供
             *           配对闸（派生证明）；取不到记录的形态不发（宁漏勿
             *           猜）。
             */
            struct OutValueEvidence
            {
                std::vector<std::string> keys;
                std::string              related_var;
                std::string              related_key;
                CXCursor                 record{};
            };

            explicit WalkerBase(
                const CollectOptions&    o,
                cg::util::PathCaseCache& cases)
                : opt(o), case_cache(cases)
            {
            }

            [[nodiscard]]
            auto norm_raw(std::string_view raw) -> std::string;

            [[nodiscard]]
            auto norm(const cg::clang::SourceLocation& loc) -> std::string;

            /** @brief 记录声明游标 -> record unique_key（项目外为空）。 */
            [[nodiscard]]
            auto record_key_of_decl(const CXCursor& decl) -> std::string;

            /** @brief 游标声明类型（剥糖）的记录 key；非记录为空。 */
            [[nodiscard]]
            auto declared_type_key(const CXCursor& c) -> std::string;

            /**
             * @brief 剥掉 libclang
             * 的透明表达式包装（UnexposedExpr/ParenExpr）。
             *
             * @internal 本 libclang 把 `new Impl` 初始化式报为 UnexposedExpr
             * （其子才是实际表达式）；不剥会让采集层的 new/转型线索全部丢失。
             */
            [[nodiscard]]
            static auto unwrap_expr(const CXCursor& e) -> CXCursor;

            /** @brief 表达式是否类型引用子（转型目标/模板名，不是操作数）。 */
            [[nodiscard]]
            static auto is_type_ref(const CXCursor& c) -> bool;

            /** @brief 显式转型的第一个真实操作数子表达式；没有则空游标。 */
            [[nodiscard]]
            static auto cast_operand(const CXCursor& cast) -> CXCursor;

            /** @brief
             * 是否显式转型表达式（static/dynamic/functional/const/
             * reinterpret）。
             */
            [[nodiscard]]
            static auto is_cast_expr(CXCursorKind k) -> bool;

            /**
             * @brief 剥掉透明包装与显式转型，返回被转型的值表达式。
             *
             * @internal 用于 `set(static_cast<I*>(p))` / `q =
             * static_cast<I*>(make())`
             * 的传播：转型目标类型是静态信息，真实动态证据在操作数一侧。
             * 只用于“传播边”（ref_var_name / call_result_key /
             * hint_from_expr）， 不用于把目标类型当作证据。
             */
            [[nodiscard]]
            static auto strip_casts(const CXCursor& e) -> CXCursor;

            /** @brief InvalidFile 系垃圾游标判定（specialized 对 pattern 成员
             *         会返回 InvalidFile 非空垃圾，is_null 不覆盖该区间）。 */
            [[nodiscard]]
            static auto is_invalid_cursor(const CXCursor& c) -> bool;

            /**
             * @brief 构造调用的实参序列（跳过类型/模板引用与自引用伪影）。
             *
             * @internal 构造折叠 CallExpr 的直接子恰是实参（构造折叠探针
             * 实证：Holder h(&d, Wrap(d), d2) 的直接子恰好三个实参）；普通
             * 函数调用"首子=被调用表达式"的约定在此不适用。防御性跳过引用
             * 本构造的子游标。
             */
            [[nodiscard]]
            static auto ctor_arguments(
                const CXCursor& expr,
                const CXCursor& ctor) -> std::vector<CXCursor>;

            /** @brief
             * 被调用函数/方法的引用（构造函数调用计入；析构/运算符除外）。 */
            [[nodiscard]]
            static auto referenced_callable(const CXCursor& call) -> CXCursor;

            /**
             * @brief 两个声明游标是否落在同一源码坐标（文件、行、列全同）。
             *
             * @internal 模板实例化体的定义位置折回主模板定义的源码坐标，
             *           显式特化的定义有独立位置；两声明不可能共享坐标，
             *           以此区分实例化折回与独立特化定义。
             */
            [[nodiscard]]
            static auto same_decl_location(
                const CXCursor& lhs,
                const CXCursor& rhs) -> bool
            {
                const cg::clang::SourceLocation a = cg::clang::location(lhs);
                const cg::clang::SourceLocation b = cg::clang::location(rhs);
                return !a.file.empty() && !b.file.empty() && a.file == b.file
                       && a.line == b.line && a.column == b.column;
            }

            /**
             * @brief 被调解析的取键基底：ref 折回主模板时优先换用特化本体
             *        自己的定义；特化没有自身定义时返回空游标。
             *
             * @internal 显式特化（template<> 写法）的定义是独立源码声明，
             *           主模板下没有它，折回主模板会把键算丢；特化本体没有
             *           自身定义时返回空游标，由调用方按解析不到目标处理，
             *           不回落到主模板。实例化体的定义位置折回主模板定义
             *           坐标，位置相同维持折回结果；ref 不是特化游标时原样
             *           返回折回结果。
             */
            [[nodiscard]]
            static auto specialization_own_definition(
                const CXCursor& ref,
                const CXCursor& prim,
                const CXCursor& folded) -> CXCursor
            {
                if (cg::clang::is_null(prim)
                    || cg::clang::equal_cursors(prim, ref))
                {
                    return folded;
                }
                const CXCursor own = cg::clang::definition_of(ref);
                if (cg::clang::is_null(own) || is_invalid_cursor(own))
                {
                    return {};
                }
                const CXCursor pattern_def = cg::clang::definition_of(prim);
                return same_decl_location(
                           own,
                           (cg::clang::is_null(pattern_def)
                            || is_invalid_cursor(pattern_def))
                               ? folded
                               : pattern_def)
                           ? folded
                           : own;
            }

            /**
             * @brief 被调子式是否为未实例化模板里的依赖成员、依赖限定名引用，
             *        或名字引用指向重载集。
             *
             * @internal 仅在调用表达式自身 referenced 为空时使用：
             *           DependentScopeDeclRefExpr（如 T::speak()）与依赖基类上
             *           的 CXXDependentScopeMemberExpr（如 this->speak()）暴露
             *           为 DeclRefExpr 或 MemberRefExpr 且规范类型形状为
             *           Dependent；未实例化模板体里的重载集被调（ADL 同名多
             *           实例形态）的名字引用 referenced 是重载集声明，两类都
             *           并非间接调用，真实目标在实例体走查时按静态边或虚调用
             *           点处理。函数指针、成员指针、模板可调用形参、解引用与
             *           下标表达式等真实间接调用均不命中本判据。
             */
            [[nodiscard]]
            static auto is_dependent_callee_ref(const CXCursor& call) -> bool;

            /**
             * @brief 类型拼写是否为 lambda 闭包类型的形状。
             *
             * @internal 闭包类型名拼写不出，引擎以 "(lambda at 文件:行:列)"
             *           形状暴露；该形状是唯一判据，可调用槽载体识别与构造
             *           绑定层识别共用这一份判断，不各写各的前缀比较。
             */
            [[nodiscard]]
            static auto is_lambda_closure_type(std::string_view spelling)
                -> bool
            {
                return spelling.starts_with("(lambda at ");
            }

            /**
             * @brief 类型线索发射的公共骨架（位置三件套 + Declared/Low
             * 默认档）。
             *
             * @internal 各发射点的指定初始化器样板收口于此：file/line/col 恒取
             * 自同一个 SourceLocation，source/confidence/fallback_reason 的
             * 传播默认（Declared/Low/"declared"）在此一次定档，差异字段
             * （type_keys/static_types/related_* 等）由调用方在返回值上覆写后
             * 再 emit_hint；norm 自带 memo 缓存，重复取 file 无额外代价。
             */
            [[nodiscard]]
            auto make_hint(
                const std::string&               owner_key,
                const std::string&               var_name,
                const cg::clang::SourceLocation& loc) -> TypeHintRec;

            void emit_hint(TypeHintRec hint);

            /** @brief 构造虚调用站点的同点定位键（caller|file|line|col）。 */
            [[nodiscard]]
            static auto virtual_site_key(const CallSiteRec& rec) -> std::string;

            /** @brief 模板实例虚调用站点的按目标虚方法合并键（五元组）。 */
            [[nodiscard]]
            static auto project_virtual_site_key(const CallSiteRec& rec)
                -> std::string;

            /**
             * @brief 发射主走查采集的正常调用点；若是虚调用，登记非依赖虚调用
             *        站点供主走查后的模板实例体走查避让。
             *
             * @param rec 主走查构造的完整调用点记录。
             */
            void emit_normal_call_site(CallSiteRec rec);

            /**
             * @brief 非函数域调用（全局变量初始化、静态成员初始化等）的实参流
             *        注入：把已解析的具体实参类型按形参位直接写入被调函数形参
             *        槽（归属调用点所在文件，按文件清除天然保持增量等价）。
             */
            void emit_non_fn_param_flow(
                const CXCursor&                  ref,
                const CallSiteRec&               rec,
                const cg::clang::SourceLocation& site);

            /**
             * @brief 登记模板实例体中采集到的虚调用站点，按目标虚方法分别合并
             *        静态接收者类型。
             *
             * @param rec        单个模板实例体中采集的虚调用点记录。
             * @param raw_callee 实例体中解析到的被调虚方法游标。
             *
             * @internal 主走查已登记的非依赖虚调用点直接跳过，避免覆盖带有
             *           接收者变量名的完整站点；同一模板调用点被多个实参类型
             *           实例化为不同虚方法时，按 (caller, file, line, col,
             *           callee_key) 各自独立成行，仅对命中同一虚方法的实例合并
             *           静态接收者类型并去重。
             */
            void record_project_virtual_site(
                CallSiteRec     rec,
                const CXCursor& node,
                const CXCursor& raw_callee);
        };

        inline auto WalkerBase::norm_raw(std::string_view raw) -> std::string
        {
            if (const auto hit = path_cache_.find(raw);
                hit != path_cache_.end())
            {
                return hit->second;
            }
            std::string result = anchored_at_spelling(
                case_cache.canonical_case_spelling(
                    cg::util::collapse_dot_segments(raw)),
                opt);
            path_cache_.emplace(std::string{raw}, result);
            return result;
        }

        inline auto WalkerBase::norm(const cg::clang::SourceLocation& loc)
            -> std::string
        {
            return norm_raw(loc.file);
        }

        inline auto WalkerBase::record_key_of_decl(const CXCursor& decl)
            -> std::string
        {
            const auto rec = cg::clang::canonical_project_record_decl(
                decl,
                [this](const cg::clang::SourceLocation& loc)
                    -> std::optional<std::string>
                {
                    std::string file = norm(loc);
                    if (!under_roots(file, opt))
                    {
                        return std::nullopt;
                    }
                    return file;
                });
            if (!rec.has_value())
            {
                return {};
            }
            return make_record_key(
                scope_of(rec->cursor),
                cg::clang::spelling(rec->cursor),
                rec->file);
        }

        inline auto WalkerBase::declared_type_key(const CXCursor& c)
            -> std::string
        {
            return record_key_of_decl(cg::clang::type_declaration(c));
        }

        inline auto WalkerBase::unwrap_expr(const CXCursor& e) -> CXCursor
        {
            return cg::clang::unwrap_expr(e);
        }

        inline auto WalkerBase::is_type_ref(const CXCursor& c) -> bool
        {
            const CXCursorKind k = cg::clang::kind(c);
            return k == CXCursor_TypeRef || k == CXCursor_TemplateRef
                   || k == CXCursor_NamespaceRef
                   || k == CXCursor_OverloadCandidate;
        }

        inline auto WalkerBase::cast_operand(const CXCursor& cast) -> CXCursor
        {
            CXCursor found{};
            for_each_child(
                cast,
                [&](const CXCursor& kid)
                {
                    if (cg::clang::is_null(found) && !is_type_ref(kid))
                    {
                        found = kid;
                    }
                });
            return found;
        }

        inline auto WalkerBase::is_cast_expr(CXCursorKind k) -> bool
        {
            return k == CXCursor_CXXStaticCastExpr
                   || k == CXCursor_CXXDynamicCastExpr
                   || k == CXCursor_CXXFunctionalCastExpr
                   || k == CXCursor_CXXConstCastExpr
                   || k == CXCursor_CXXReinterpretCastExpr ||
                   // C 风格转型（(IFn)p / (void*)&f——逃逸集形态的主
                   // 流包裹层）补入；此前 strip_casts 对其整层不剥。
                   k == CXCursor_CStyleCastExpr;
        }

        inline auto WalkerBase::strip_casts(const CXCursor& e) -> CXCursor
        {
            CXCursor cur = e;
            for (int depth = 0; depth < 16; ++depth)
            {
                cur = unwrap_expr(cur);
                if (!is_cast_expr(cg::clang::kind(cur)))
                {
                    return cur;
                }
                const CXCursor operand = cast_operand(cur);
                if (cg::clang::is_null(operand))
                {
                    return cur;
                }
                cur = operand;
            }
            return cur;
        }

        inline auto WalkerBase::is_invalid_cursor(const CXCursor& c) -> bool
        {
            const CXCursorKind k = cg::clang::kind(c);
            return k >= CXCursor_FirstInvalid && k <= CXCursor_LastInvalid;
        }

        inline auto WalkerBase::ctor_arguments(
            const CXCursor& expr,
            const CXCursor& ctor) -> std::vector<CXCursor>
        {
            std::vector<CXCursor> args;
            const std::string     ctor_usr = cg::clang::usr(ctor);
            for_each_child(
                expr,
                [&](const CXCursor& kid)
                {
                    if (is_type_ref(kid))
                    {
                        return;
                    }
                    const CXCursor kid_ref =
                        cg::clang::referenced(unwrap_expr(kid));
                    if (!cg::clang::is_null(kid_ref)
                        && cg::clang::usr(kid_ref) == ctor_usr)
                    {
                        return;
                    }
                    args.push_back(kid);
                });
            return args;
        }

        inline auto WalkerBase::referenced_callable(const CXCursor& call)
            -> CXCursor
        {
            CXCursor ref = cg::clang::referenced(call);
            if (cg::clang::is_null(ref))
            {
                return ref;
            }
            const CXCursorKind k = cg::clang::kind(ref);
            // Constructor 放行（构造注入半边：构造调用进 call_sites 供全局
            // 传播的出参回填消费）；实参 >=1 的收录门槛在 call_site
            // 侧。析构与 ConversionFunction 维持不收录。
            if (k != CXCursor_CXXMethod && k != CXCursor_FunctionDecl
                && k != CXCursor_FunctionTemplate && k != CXCursor_Constructor)
            {
                return CXCursor{};
            }
            const std::string name = cg::clang::spelling(ref);
            if (name.starts_with("operator") || name.starts_with("_M_")
                || name.starts_with("__") || name.starts_with("_X"))
            {
                return CXCursor{};
            }
            return cg::clang::primary_template_of(ref);
        }

        inline auto WalkerBase::is_dependent_callee_ref(const CXCursor& call)
            -> bool
        {
            const CXCursor first = cg::clang::first_direct_child(call);
            if (cg::clang::is_null(first))
            {
                return false;
            }
            const CXCursor     callee = unwrap_expr(first);
            const CXCursorKind k = cg::clang::kind(callee);
            if (k == CXCursor_OverloadedDeclRef)
            {
                return true;
            }
            if (k != CXCursor_DeclRefExpr && k != CXCursor_MemberRefExpr)
            {
                return false;
            }
            // 未实例化模板体里的重载集被调（ADL 同名多实例形态：CallExpr
            // 的 referenced 为空，名字引用的 referenced 是重载集声明），
            // 名字引用的规范类型不是依赖类型，按引用目标形状补判——这类
            // 调用的真实目标只能等实例体再定，先按依赖被调拦下。
            if (cg::clang::kind(cg::clang::referenced(callee))
                == CXCursor_OverloadedDeclRef)
            {
                return true;
            }
            return cg::clang::canonical_type_class(callee)
                   == cg::clang::TypeClass::Dependent;
        }

        inline auto WalkerBase::make_hint(
            const std::string&               owner_key,
            const std::string&               var_name,
            const cg::clang::SourceLocation& loc) -> TypeHintRec
        {
            TypeHintRec hint;
            hint.owner_key = owner_key;
            hint.var_name = var_name;
            hint.file = norm(loc);
            hint.line = static_cast<int>(loc.line);
            hint.col = static_cast<int>(loc.column);
            hint.source = HintSource::Declared;
            hint.confidence = Confidence::Low;
            hint.fallback_reason = "declared";
            return hint;
        }

        inline void WalkerBase::emit_hint(TypeHintRec hint)
        {
            if (hint.owner_key.empty() || hint.var_name.empty())
            {
                return;
            }
            std::ranges::sort(hint.type_keys);
            hint.type_keys.erase(
                std::unique(hint.type_keys.begin(), hint.type_keys.end()),
                hint.type_keys.end());
            std::ranges::sort(hint.static_types);
            hint.static_types.erase(
                std::unique(hint.static_types.begin(), hint.static_types.end()),
                hint.static_types.end());
            const bool declared_static = hint.source == HintSource::Declared
                                         && !hint.static_types.empty();
            const bool param_slot = hint.source == HintSource::ParamFlow;
            if (!declared_static && !param_slot && hint.type_keys.empty()
                && hint.related_var.empty() && hint.related_key.empty())
            {
                return; // 没有传播价值
            }
            const std::string key = std::format(
                "{}|{}|{}|{}|{}|{}",
                hint.owner_key,
                hint.var_name,
                hint.file,
                hint.line,
                hint.col,
                static_cast<int>(hint.source));
            if (hint_seen_.insert(key).second)
            {
                out.hints.push_back(std::move(hint));
            }
        }

        inline auto WalkerBase::virtual_site_key(const CallSiteRec& rec)
            -> std::string
        {
            return std::format(
                "{}|{}|{}|{}",
                rec.caller_key,
                rec.file,
                rec.line,
                rec.col);
        }

        inline auto WalkerBase::project_virtual_site_key(const CallSiteRec& rec)
            -> std::string
        {
            return std::format(
                "{}|{}|{}|{}|{}",
                rec.caller_key,
                rec.file,
                rec.line,
                rec.col,
                rec.callee_key);
        }

        inline void WalkerBase::emit_normal_call_site(CallSiteRec rec)
        {
            if (rec.is_virtual)
            {
                normal_virt_sites_.insert(virtual_site_key(rec));
            }
            out.call_sites.push_back(std::move(rec));
        }

        inline void WalkerBase::emit_non_fn_param_flow(
            const CXCursor&                  ref,
            const CallSiteRec&               rec,
            const cg::clang::SourceLocation& site)
        {
            if (rec.arg_types.empty())
            {
                return;
            }
            CXCursor def = cg::clang::resolve_definition(ref);
            if (cg::clang::is_null(def))
            {
                def = ref;
            }
            const std::string def_file = norm(cg::clang::location(def));
            if (!under_roots(def_file, opt))
            {
                return;
            }
            const std::string owner_key = function_key_of(def, def_file);
            int               param_index = 0;
            cg::clang::children(
                def,
                [&](const CXCursor& ch) -> bool
                {
                    if (cg::clang::kind(ch) != CXCursor_ParmDecl)
                    {
                        return false;
                    }
                    const int ordinal = param_index++;
                    if (static_cast<std::size_t>(ordinal)
                        >= rec.arg_types.size())
                    {
                        return false;
                    }
                    const std::vector<std::string>& types =
                        rec.arg_types[ordinal];
                    if (types.empty())
                    {
                        return false;
                    }
                    const std::string pname = cg::clang::spelling(ch);
                    if (pname.empty())
                    {
                        return false;
                    }
                    TypeHintRec hint = make_hint(owner_key, pname, site);
                    hint.type_keys = types;
                    hint.source = HintSource::ParamFlow;
                    hint.confidence =
                        types.size() > 1 ? Confidence::Low : Confidence::Medium;
                    hint.fallback_reason = types.size() > 1
                                               ? "param_flow_multiple"
                                               : "param_flow_single";
                    hint.param_index = ordinal;
                    emit_hint(std::move(hint));
                    return false;
                });
        }

        inline void WalkerBase::record_project_virtual_site(
            CallSiteRec     rec,
            const CXCursor& node,
            const CXCursor& raw_callee)
        {
            if (normal_virt_sites_.contains(virtual_site_key(rec)))
            {
                return;
            }
            if (const std::string recv_key = record_key_of_decl(
                    cg::clang::virtual_call_receiver_decl(
                        node,
                        host_fn_,
                        raw_callee));
                !recv_key.empty())
            {
                rec.static_receiver_types.assign(1, recv_key);
            }
            const std::string key = project_virtual_site_key(rec);
            const auto [it, fresh] =
                proj_virt_site_of_.try_emplace(key, out.call_sites.size());
            if (fresh)
            {
                out.call_sites.push_back(std::move(rec));
                return;
            }
            std::vector<std::string>& dst =
                out.call_sites[it->second].static_receiver_types;
            for (std::string& t : rec.static_receiver_types)
            {
                cg::util::push_unique(dst, std::move(t));
            }
        }

    } // namespace collect_detail

} // namespace cg::analysis
