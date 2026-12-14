/**
 * @module cg.analysis.collect
 *
 * @brief 从 libclang AST 收集动态派发分析所需的采集层事实：每个函数内的
 *        类型线索（声明类型、new/聚合初始化、make_unique/make_shared、
 *        转型、取地址、同函数别名、实参/返回槽）与每个项目内调用点
 *        （接收者名字、静态类型、实参类型）。
 *
 * 本模块是采集器家族的顶层单元：放入口 collect 与走查器类 Walker 的走查
 * 编排层，并再导出公共辅助单元与走查器的各层单元。Walker 是一条公有
 * 继承链的最上层：每层一个单元、继承下一层，链头 WalkerBase 放数据成员、
 * 嵌套类型与被多层共用的小函数。
 *
 * @internal 只依赖 cg.clang/cg.util/cg.analysis.model 与本家族的各子单元。
 *           产出的 TuAnalysis 是纯数据（无 CXCursor），与 TuExtract 并列流入
 *           串行存储阶段；worker 线程安全由“每个 worker 一个 PathCaseCache”
 *           保证。
 */
export module cg.analysis.collect;

import std;
import cg.util;
import cg.clang;
import cg.analysis.model;

export import cg.analysis.collect.common;
export import cg.analysis.collect.base;
export import cg.analysis.collect.cursor;
export import cg.analysis.collect.shape;
export import cg.analysis.collect.resolve;
export import cg.analysis.collect.types;
export import cg.analysis.collect.decls;
export import cg.analysis.collect.receiver;
export import cg.analysis.collect.hint;
export import cg.analysis.collect.callsite;

export namespace cg::analysis
{

    /**
     * @brief 收集一个已解析翻译单元的采集层事实。调用方必须在 crash guard
     *        之后调用（与 extract 同一纪律）。
     */
    [[nodiscard]]
    auto collect(
        const cg::clang::ParsedTu& parsed,
        const CollectOptions&      opt,
        cg::util::PathCaseCache&   case_cache) -> TuAnalysis;

    namespace collect_detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct Walker : public WalkerCallsite
        {
            using WalkerCallsite::WalkerCallsite;

            void function(const CXCursor& c);

            void visit(const CXCursor& c, Ctx& ctx);

            void run(const CXCursor& root);
        };

        void Walker::function(const CXCursor& c)
        {
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt))
            {
                // 界外模板实例化体：定义不在 roots 但随本 TU 实例化（
                // specialized_template 非 null = 实例非本尊）。轻量采集
                // 只记"体内对形参的调用"（泛型算法把形参当可调用物），不
                // 收符号不收其它结构——std::sort/thread 的 comp(a,b) 类
                // 回调契约点由此进入实例桥。
                if (!cg::clang::is_definition(c))
                {
                    return;
                }
                const CXCursor tmpl = cg::clang::specialized_template(c);
                if (cg::clang::is_null(tmpl) || is_invalid_cursor(tmpl))
                {
                    return;
                }
                external_instance_body(c);
                return;
            }
            const bool pure = cg::clang::kind(c) == CXCursor_CXXMethod
                              && cg::clang::is_pure_virtual(c);
            const bool defaulted = cg::clang::is_defaulted_method(c);
            if (!cg::clang::is_definition(c) && !pure && !defaulted)
            {
                return;
            }
            Ctx inner;
            inner.fn_key = function_key_of(c, file);
            inner.record_key =
                record_key_of_decl(cg::clang::semantic_parent(c));
            inner.param_index = 0;
            inner.fn_decl = c;
            const CXCursor prev_host_fn = host_fn_;
            host_fn_ = c;
            const std::vector<CXCursor> fn_kids = direct_children(c);
            // 断链 2a：构造函数的成员初始化列表——libclang 把每个初始化项
            // 暴露为"引用字段的 MemberRef 游标 + 同级后随的初始化表达式"
            // （实测），MemberRef 标记配对后随首个非类型子表达式后仍
            // 照常 visit（初始化表达式内的构造调用点等既有行为不变）。
            const bool is_ctor = cg::clang::kind(c) == CXCursor_Constructor;
            for (std::size_t i = 0; i < fn_kids.size(); ++i)
            {
                if (is_ctor
                    && cg::clang::kind(fn_kids[i]) == CXCursor_MemberRef)
                {
                    const CXCursor fld = cg::clang::referenced(fn_kids[i]);
                    if (!cg::clang::is_null(fld)
                        && cg::clang::kind(fld) == CXCursor_FieldDecl)
                    {
                        for (std::size_t j = i + 1; j < fn_kids.size(); ++j)
                        {
                            if (is_type_ref(fn_kids[j]))
                            {
                                continue;
                            }
                            ctor_shell_field_init(fld, fn_kids[j], inner);
                            break;
                        }
                    }
                }
                visit(fn_kids[i], inner);
            }
            host_fn_ = prev_host_fn;
        }

        void Walker::visit(const CXCursor& c, Ctx& ctx)
        {
            const CXCursorKind k = cg::clang::kind(c);
            switch (k)
            {
            case CXCursor_FunctionDecl:
            case CXCursor_FunctionTemplate:
            case CXCursor_CXXMethod:
            case CXCursor_Constructor:
            case CXCursor_Destructor:
                function(c);
                return;
            case CXCursor_VarDecl:
                local_var(c, ctx);
                // 初始化表达式内的调用仍需收集。
                for_each_child(c, [&](const CXCursor& ch) { visit(ch, ctx); });
                return;
            case CXCursor_ParmDecl:
                parameter(c, ctx);
                return;
            case CXCursor_FieldDecl:
                field_decl(c);
                return;
            case CXCursor_ClassTemplate:
                passthrough_wrapper_decl(c);
                for_each_child(c, [&](const CXCursor& ch) { visit(ch, ctx); });
                return;
            case CXCursor_BinaryOperator:
                assignment(c, ctx);
                for_each_child(c, [&](const CXCursor& ch) { visit(ch, ctx); });
                return;
            case CXCursor_UnaryOperator:
                address_of_evidence(c, ctx);
                for_each_child(c, [&](const CXCursor& ch) { visit(ch, ctx); });
                return;
            case CXCursor_ReturnStmt:
                return_stmt(c, ctx);
                for_each_child(c, [&](const CXCursor& ch) { visit(ch, ctx); });
                return;
            case CXCursor_CXXForRangeStmt:
            {
                // range-for 是独立语句种类（kind 225）：落在 default 会静默
                // 递归、链接行永不发射（预研 v1 的 no-op 教训），必须显式
                // 接管。循环变量（首子 VarDecl）不递归——其动态证据一律由
                // 链接行继承，值绑定的拷贝构造形态（aggregate/静态行）不是
                // 元素证据，混入会把唯一的元素证据稀释成槽级并集 Low。
                for_range_stmt(c, ctx);
                const std::vector<CXCursor> range_kids = direct_children(c);
                for (std::size_t i = 1; i < range_kids.size(); ++i)
                {
                    visit(range_kids[i], ctx);
                }
                return;
            }
            case CXCursor_CallExpr:
                call_site(c, ctx);
                for_each_child(c, [&](const CXCursor& ch) { visit(ch, ctx); });
                return;
            case CXCursor_LambdaExpr:
            {
                // lambda 登记（def 事件）：体内语句仍按外层函数语境采集
                // （首版语义：lambda 体的调用点算外层函数的调用点）。
                const cg::clang::SourceLocation loc = cg::clang::location(c);
                if (under_roots(norm(loc), opt))
                {
                    (void)lambda_key_of(loc);
                }
                for_each_child(c, [&](const CXCursor& ch) { visit(ch, ctx); });
                return;
            }
            default:
                for_each_child(c, [&](const CXCursor& ch) { visit(ch, ctx); });
                return;
            }
        }

        void Walker::run(const CXCursor& root)
        {
            Ctx ctx;
            for_each_child(root, [&](const CXCursor& ch) { visit(ch, ctx); });
            walk_project_template_instances(root);
            std::ranges::stable_sort(
                out.hints,
                [](const TypeHintRec& a, const TypeHintRec& b)
                {
                    return std::tie(
                               a.owner_key,
                               a.var_name,
                               a.file,
                               a.line,
                               a.col,
                               a.source)
                           < std::tie(
                               b.owner_key,
                               b.var_name,
                               b.file,
                               b.line,
                               b.col,
                               b.source);
                });
            std::ranges::stable_sort(
                out.call_sites,
                [](const CallSiteRec& a, const CallSiteRec& b)
                {
                    return std::tie(
                               a.caller_key,
                               a.file,
                               a.line,
                               a.col,
                               a.callee_key,
                               a.callee.name)
                           < std::tie(
                               b.caller_key,
                               b.file,
                               b.line,
                               b.col,
                               b.callee_key,
                               b.callee.name);
                });
            std::ranges::stable_sort(
                out.passthrough_wrappers,
                [](const PassthroughWrapperRec& a,
                   const PassthroughWrapperRec& b)
                {
                    return std::tie(a.wrapper_key, a.getter_key)
                           < std::tie(b.wrapper_key, b.getter_key);
                });
        }

    } // namespace collect_detail

    inline auto collect(
        const cg::clang::ParsedTu& parsed,
        const CollectOptions&      opt,
        cg::util::PathCaseCache&   case_cache) -> TuAnalysis
    {
        collect_detail::Walker walker{opt, case_cache};
        if (parsed.tu.valid())
        {
            walker.run(parsed.tu.cursor());
        }
        walker.out.main_file = parsed.tu.file();
        return std::move(walker.out);
    }

} // namespace cg::analysis
