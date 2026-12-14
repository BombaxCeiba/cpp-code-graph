/**
 * @module cg.extract.visitor
 *
 * @brief 单个翻译单元 -> TuExtract。对整棵游标树（含被包含头）的一次
 *        先序走查，构建仅定义的符号记录、带延迟解析 callee 元数据的
 *        call/extends/overrides/type_alias/friend_of/specializes 边记录、
 *        以及 token 扫描的 include 记录。
 *
 * 一切以索引根允许清单为闸（仅项目文件；系统头不产出节点、边、
 * includes）。纯函数：无数据库，除 cg.clang 已持有的内容与身份规范化
 * 所需的路径拼写探测（目录列举，有缓存）外无 I/O。
 *
 * 本模块是抽取走查器家族的顶层单元：放入口 extract 与走查器类 Walker 的
 * 走查编排层（按游标种类分派、需要下潜子树的发射函数），并再导出公共辅助
 * 单元与走查器的其余两层。Walker 是一条公有继承链的最上层：每层一个单元、
 * 继承下一层，链头 WalkerBase 放数据成员、嵌套类型与被多层共用的小函数，
 * 中间的 WalkerEmit 放按游标种类发射记录与边、不下潜子树的函数。
 *
 * @internal
 * 走查机理：走查自驱递归。children() 回调在处理完每个游标后返回
 * false（不下潜），每个需要子树的分支显式调用 walk_children——因此
 * 每个游标恰好被访问一次。每个符号的 scope、parent 与命名空间来自
 * 游标的语义父节点、从不来自走查位置：类外成员定义（.cpp 里的
 * Circle::area）没有可继承的词法记录上下文。
 */
export module cg.extract.visitor;

import std;
import cg.util;
import cg.util.cstd;
import cg.clang;
import cg.extract.model;
export import cg.extract.visitor.common;
export import cg.extract.visitor.base;
export import cg.extract.visitor.emit;

export namespace cg::extract
{

    namespace detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct Walker : public WalkerEmit
        {
            using WalkerEmit::WalkerEmit;

            /**
             * @brief 只下潜 `c` 的直接子游标；clang 从不自动递归（回调处理后
             *        返回 false），因此每个游标每次走查恰好访问一次。
             */
            void walk_children(const CXCursor& c, const Ctx& ctx)
            {
                cg::clang::children(
                    c,
                    [&](const CXCursor& ch)
                    {
                        visit(ch, ctx);
                        return false; // visit() 在需要处显式下潜
                    });
            }

            /**
             * @brief 按游标种类分派。
             *
             * @internal
             * ParmDecl 分支：参数的声明类型引用外围函数拥有的记录（USES）；
             * 默认实参表达式继续走查以捕获调用。default 分支（命名空间、
             * 语句、表达式、模板参数）：自身无符号，但其子树重要。
             */
            void visit(const CXCursor& c, const Ctx& ctx);

            /**
             * @brief 记录类游标 -> SymbolRec + 特化边 + 子树走查。
             *
             * @internal
             * 类模板的完整特化以普通 Class/StructDecl 形态出现、带非空的
             * specialized-template 游标。隐式实例化在每个使用点物化（实测大库
             * 显示 IidHolder`<T>` 记录按接口堆积）——而 libclang 无法把它们与
             * 显式特化区分开。两者都折叠到主模板的节点（DESIGN 的"仅主模板"
             * 存储立场）——但仅当主模板确实【定义】在项目内：仅声明的主模板
             * （实测大库的 `template<typename T> struct IidHolder;`
             * 模式）不可能
             * 被实例化，因此每个特化游标都是用户书写的显式代码、保留自己的
             * 节点。主模板在根之外（std::hash`<T>` 等）的特化也保留。特化 ->
             * 主模板边（clang_getSpecializedCursorTemplate；模板策略选项 1 加
             * 带守卫的选项 3 探针）：主模板必须是根内已定义的记录——仅声明的
             * 主模板没有节点，specializes 边会键落空。主模板游标对两处用途
             * （折叠检查 + specializes 边）只取一次：
             * clang_getSpecializedCursorTemplate 是走查中较贵的游标调用之一。
             */
            void record_of(const CXCursor& c, const Ctx& ctx);

            /**
             * @brief 函数形游标 -> SymbolRec + overrides 边 + 返回类型 USES +
             *        函数体走查。
             *
             * @internal
             * overrides：libclang 解析基类链（含 ~D -> ~B）。返回类型 USES：
             * 构造/析构函数没有结果类型——类型走查对它们无产出；参数与局部量
             * 在走查下方各自的游标处处理。
             */
            void function_of(const CXCursor& c, const Ctx& ctx);

            /**
             * @brief 变量游标 -> SymbolRec（仅命名空间/类作用域）+ USES。
             *
             * @internal
             * 仅命名空间/类作用域——局部量与参数不作为符号保留（存储经济），
             * 但局部量的声明类型仍引用外围
             * 函数拥有的记录（USES），其初始化器仍可含调用。走查上下文是
             * 唯一可靠的判别器：fn_key 恰好在函数体内被设置。
             */
            void var_of(const CXCursor& c, const Ctx& ctx)
            {
                if (!ctx.fn_key.empty())
                {
                    uses_edges_of(c, ctx.fn_key, edge_attrs::uses_site_local);
                    walk_children(c, ctx);
                    return;
                }
                const cg::clang::SourceLocation loc = cg::clang::location(c);
                const std::string               file = norm(loc);
                if (!under_roots(file, opt))
                {
                    return;
                }
                SymbolRec s = base_symbol(c, SymKind::Variable, loc, file);
                s.name = cg::clang::spelling(c);
                if (is_constexpr_decl(c))
                {
                    s.flags |= sym_flags::is_constexpr;
                }
                const std::string key = push_symbol(std::move(s));
                uses_edges_of(c, key, edge_attrs::uses_site_variable);
            }

            void enum_of(const CXCursor& c, const Ctx& ctx)
            {
                const cg::clang::SourceLocation loc = cg::clang::location(c);
                const std::string               file = norm(loc);
                if (!under_roots(file, opt) || !cg::clang::is_definition(c))
                {
                    return;
                }
                const std::string enum_name = cg::clang::spelling(c);
                SymbolRec s = base_symbol(c, SymKind::Enumeration, loc, file);
                s.name = enum_name;
                const std::string key = push_symbol(std::move(s));

                Ctx inner = ctx;
                inner.parent_key = key;
                walk_children(c, inner);
            }
        };

        void Walker::visit(const CXCursor& c, const Ctx& ctx)
        {
            if (bridge_ != nullptr && skip_cached_file(c))
            {
                return; // 该文件分区已回放，子树整体跳过
            }
            const CXCursorKind k = cg::clang::kind(c);
            switch (k)
            {
            case CXCursor_InclusionDirective:
                include_of(c);
                return;
            case CXCursor_ModuleImportDecl:
                import_of(c);
                return;
            case CXCursor_ClassDecl:
            case CXCursor_StructDecl:
            case CXCursor_UnionDecl:
            case CXCursor_ClassTemplate:
            case CXCursor_ClassTemplatePartialSpecialization:
                record_of(c, ctx);
                return;
            case CXCursor_FunctionDecl:
            case CXCursor_FunctionTemplate:
            case CXCursor_CXXMethod:
            case CXCursor_Constructor:
            case CXCursor_Destructor:
                function_of(c, ctx);
                return;
            case CXCursor_FieldDecl:
                field_of(c, ctx);
                return;
            case CXCursor_ParmDecl:
                if (!ctx.fn_key.empty())
                {
                    uses_edges_of(c, ctx.fn_key, edge_attrs::uses_site_param);
                }
                walk_children(c, ctx);
                return;
            case CXCursor_VarDecl:
                var_of(c, ctx);
                return;
            case CXCursor_EnumDecl:
                enum_of(c, ctx);
                return;
            case CXCursor_EnumConstantDecl:
                enum_constant_of(c, ctx);
                return;
            case CXCursor_TypedefDecl:
            case CXCursor_TypeAliasDecl:
                alias_of(c, ctx);
                return;
            case CXCursor_FriendDecl:
                friend_of(c, ctx);
                return;
            case CXCursor_CXXBaseSpecifier:
                base_spec_of(c, ctx);
                return;
            case CXCursor_CallExpr:
            case CXCursor_MemberRefExpr:
                call_of(c, ctx);
                walk_children(c, ctx);
                return;
            case CXCursor_LambdaExpr:
            {
                bool generic_lambda = ctx.in_generic_lambda;
                if (!generic_lambda)
                {
                    cg::clang::children(
                        c,
                        [&](const CXCursor& ch)
                        {
                            const CXCursorKind ck = cg::clang::kind(ch);
                            if (is_template_param_kind(ck))
                            {
                                generic_lambda = true;
                            }
                            else if (ck == CXCursor_ParmDecl)
                            {
                                const std::string cs =
                                    cg::clang::canonical_type_spelling(ch);
                                if (cs.find("type-parameter-")
                                    != std::string::npos)
                                {
                                    generic_lambda = true;
                                }
                            }
                            return false;
                        });
                }
                if (generic_lambda != ctx.in_generic_lambda)
                {
                    Ctx inner = ctx;
                    inner.in_generic_lambda = true;
                    walk_children(c, inner);
                }
                else
                {
                    walk_children(c, ctx);
                }
                return;
            }
            default:
                walk_children(c, ctx);
                return;
            }
        }

        void Walker::record_of(const CXCursor& c, const Ctx& ctx)
        {
            static const bool DEBUG =
                cg::util::cstd::get_env("CCG_DEBUG_RECS").has_value();
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            if (DEBUG)
            {
                std::println(
                    std::cerr,
                    "REC kind={} name=[{}] file=[{}] roots={}",
                    static_cast<int>(cg::clang::kind(c)),
                    cg::clang::spelling(c),
                    file,
                    under_roots(file, opt) ? 1 : 0);
            }
            if (!under_roots(file, opt))
            {
                return; // 外部定义不产节点
            }
            if (!cg::clang::is_definition(c))
            {
                return; // 前向声明：无成员可访问
            }

            const CXCursorKind k = cg::clang::kind(c);

            // 显式全特化（template<> struct X`<int>` 顶层可见的 StructDecl
            // 系 + prim 非空）不再折叠：登记符号（名带实参，与偏特化同形
            // 态）+ 发 Specializes + 成员遍历——与显式偏特化同路。隐式实
            // 例化不进顶层遍历，不受此影响（探针定论）。
            const CXCursor prim = cg::clang::specialized_template(c);

            const std::string rec_name = display_name_of(c);
            SymbolRec         s = base_symbol(c, SymKind::Record, loc, file);
            s.name = rec_name;
            if (k == CXCursor_StructDecl)
            {
                s.flags |= sym_flags::is_struct;
            }
            if (k == CXCursor_UnionDecl)
            {
                s.flags |= sym_flags::is_union;
            }
            if (k == CXCursor_ClassTemplate)
            {
                s.flags |= sym_flags::is_template;
                s.template_params = template_params_of(c);
            }
            if (k == CXCursor_ClassTemplatePartialSpecialization)
            {
                s.flags |= sym_flags::is_template | sym_flags::is_partial_spec;
                s.template_params = template_params_of(c);
            }
            // 显式全特化/特化实例 decl（StructDecl 系 + prim 非空）：模板
            // 实例语义（无 is_partial_spec——非声明级偏特化）。
            if ((k == CXCursor_StructDecl || k == CXCursor_ClassDecl
                 || k == CXCursor_UnionDecl)
                && !cg::clang::is_null(prim))
            {
                s.flags |= sym_flags::is_template;
            }
            // C++ final 语法位：final 记录在 libclang 的直接子游标里暴露
            // CXXFinalAttr（非 final 记录没有该子游标——探针实证），子游标
            // 存在性即源码硬证据。消费方是 dispatch 静态决议的 final 并集
            // 口径（语法位不依赖 extends 图完备性）。attr 无子树，回调两
            // 个方向都返回 false（不下探，只扫兄弟）。
            cg::clang::children(
                c,
                [&](const CXCursor& ch)
                {
                    if (cg::clang::kind(ch) == CXCursor_CXXFinalAttr)
                    {
                        s.flags |= sym_flags::is_final;
                    }
                    return false;
                });

            const std::string key = push_symbol(std::move(s));

            const CXCursor& primary = prim;
            if (!cg::clang::is_null(primary) && !key.empty())
            {
                const CXCursor    pdef = cg::clang::definition_of(primary);
                const std::string pfile = cg::clang::is_null(pdef)
                                              ? std::string{}
                                              : norm(cg::clang::location(pdef));
                if (!cg::clang::is_null(pdef) && under_roots(pfile, opt)
                    && cg::clang::is_record_kind(cg::clang::kind(pdef)))
                {
                    EdgeRec e;
                    e.src_key = key;
                    e.dst.key = make_record_key(
                        scope_of(pdef),
                        display_name_of(pdef),
                        pfile);
                    e.dst.is_key = true;
                    e.kind = EdgeKind::Specializes;
                    e.site_file = file;
                    e.site_line = static_cast<int>(loc.line);
                    const int argc = cg::clang::num_template_arguments(c);
                    e.attrs =
                        static_cast<std::uint32_t>(std::clamp(argc, 0, 15))
                        << edge_attrs::template_arg_shift;
                    out.edges.push_back(std::move(e));
                }
            }

            Ctx inner = ctx;
            inner.parent_key = key;
            inner.fn_key.clear(); // 类作用域不在函数体内
            inner.in_template =
                ctx.in_template || k == CXCursor_ClassTemplate
                || k == CXCursor_ClassTemplatePartialSpecialization;
            inner.in_generic_lambda = false;
            walk_children(c, inner);
        }

        void Walker::function_of(const CXCursor& c, const Ctx& ctx)
        {
            const CXCursorKind k = cg::clang::kind(c);
            const bool         pure =
                (k == CXCursor_CXXMethod) && cg::clang::is_pure_virtual(c);
            const bool defaulted = cg::clang::is_defaulted_method(c);
            if (!cg::clang::is_definition(c) && !pure && !defaulted)
            {
                return; // 仅声明（纯虚函数是例外）
            }

            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt))
            {
                return;
            }

            SymbolRec s = base_function_symbol(c, loc, file);
            s.param_types = cg::clang::arg_type_spellings(c);
            if (s.const_method)
            {
                s.flags |= sym_flags::is_const;
            }
            if (cg::clang::is_virtual_method(c))
            {
                s.flags |= sym_flags::is_virtual;
            }
            if (pure)
            {
                s.flags |= sym_flags::is_pure_virtual;
            }
            if (cg::clang::is_static_method(c))
            {
                s.flags |= sym_flags::is_static;
            }
            if (k == CXCursor_FunctionTemplate)
            {
                s.flags |= sym_flags::is_template;
                s.template_params = template_params_of(c);
            }
            if (is_constexpr_decl(c))
            {
                s.flags |= sym_flags::is_constexpr;
            }
            // 方法级 C++ final：与 record 侧同一判据、宿主换成方法——
            // CXXMethod/Destructor 的直接子游标含 CXXFinalAttr 即源码硬
            // 证据（final 只允许修饰虚函数，自由函数/构造天然无此游标；
            // 类外定义的定义游标保留该位，库内符号取自定义处）。方法符
            // 号与 record 符号共用 is_final 位（双宿主语义见 sym_flags 处
            // 注释），消费方是 dispatch 静态决议的方法级 final 接力判定。
            // attr 无子树，回调两个方向都返回 false（不下探，只扫兄弟）。
            if (k == CXCursor_CXXMethod || k == CXCursor_Destructor)
            {
                cg::clang::children(
                    c,
                    [&](const CXCursor& ch)
                    {
                        if (cg::clang::kind(ch) == CXCursor_CXXFinalAttr)
                        {
                            s.flags |= sym_flags::is_final;
                        }
                        return false;
                    });
            }

            const std::string key = push_symbol(std::move(s));

            if ((k == CXCursor_CXXMethod || k == CXCursor_Destructor)
                && !key.empty())
            {
                for (const CXCursor& o : cg::clang::overridden(c))
                {
                    if (!under_roots(norm(cg::clang::location(o)), opt))
                    {
                        continue; // 外部基类（如 std streambuf 的方法）
                    }
                    EdgeRec e;
                    e.src_key = key;
                    e.dst.meta = callee_meta(o);
                    e.kind = EdgeKind::Overrides;
                    e.site_file = file;
                    e.site_line = static_cast<int>(loc.line);
                    out.edges.push_back(std::move(e));
                }
            }

            uses_edges_of(c, key, edge_attrs::uses_site_return);

            Ctx inner = ctx;
            inner.fn_key = key;
            bool in_tpl = ctx.in_template || k == CXCursor_FunctionTemplate;
            for (CXCursor sp = cg::clang::semantic_parent(c);
                 !in_tpl && !cg::clang::is_null(sp);
                 sp = cg::clang::semantic_parent(sp))
            {
                const CXCursorKind spk = cg::clang::kind(sp);
                if (spk == CXCursor_ClassTemplate
                    || spk == CXCursor_ClassTemplatePartialSpecialization)
                {
                    in_tpl = true;
                }
                else if (!cg::clang::is_scope_kind(spk))
                {
                    break;
                }
            }
            inner.in_template = in_tpl;
            inner.in_generic_lambda = false;
            walk_children(c, inner);
        }

    } // namespace detail

    /**
     * @brief 抽取一个已解析的翻译单元。纯函数：同样输入、同样记录（按树
     *        序；case_cache 只备忘磁盘探测，从不改变结果）。错误原样拷入
     *        结果。
     *
     * @internal
     * case_cache 是调用方持有的每工人 PathCaseCache——整个运行期间每个
     * 抽取工人一个实例，而非每翻译单元一个。
     *
     * head_bridge（头缓存查询桥，可空）非空时启用子树跳过与分区回放：命中的
     * 非主文件不再逐游标走查，缓存分区按记录序回放（详见链头类 WalkerBase
     * 里 bridge_ 的注释）。桥由调用方保证本 TU 解析期内的指针稳定性，实现
     * 自带并发安全。
     */
    [[nodiscard]]
    inline auto extract(
        const cg::clang::ParsedTu& parsed,
        const ExtractOptions&      opt,
        cg::util::PathCaseCache&   case_cache,
        const HeadCacheBridge*     head_bridge = nullptr) -> TuExtract
    {
        detail::Walker w{opt, case_cache};
        w.bridge_ = head_bridge;
        w.out.main_file = detail::anchored_at_spelling(
            case_cache.canonical_case_spelling(
                cg::util::norm_path(parsed.tu.file())),
            opt);
        for (const cg::clang::Diagnostic& d : parsed.errors)
        {
            w.out.errors.push_back(d.spelling);
        }
        w.walk_children(parsed.tu.cursor(), detail::Ctx{});
        w.walk_template_instances(parsed.tu.cursor());
        return std::move(w.out);
    }

} // namespace cg::extract
