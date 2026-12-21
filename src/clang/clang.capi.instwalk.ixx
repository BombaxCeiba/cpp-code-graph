module;
#include <clang-c/Index.h> // 第三方头文件，仅限全局模块片段

/**
 * @module cg.clang.capi.instwalk
 *
 * @brief 模板实例体走查的唯一实现（抽取层与分析层共用）：从整棵翻译单元
 *        语法树收集同源使用点种子，按实例唯一编号去重，等种子全部收齐后再以
 *        严格广度优先次序、在单翻译单元固定预算内排空并走查实例函数体。
 *
 * @internal
 * 种子发现、主模板归约、去重、广度优先排空顺序、预算与截断判定、实例体内的
 * 调用表达式遍历全部收口在本单元。抽取层与分析层各自只提供“遇到实例与实例体
 * 内调用表达式要做什么”的回调，绝不各自维护走查逻辑，确保两层看到的实例集合、
 * 次序与截断点严格一致。
 */
export module cg.clang.capi.instwalk;

import std;
import cg.util;
import cg.util.cstd;
import cg.clang.capi.model;
import cg.clang.capi.cursor;
import cg.clang.capi.type;

export {
    using ::CXCursor;
    using ::CXCursorKind;
}

export namespace cg::clang
{

    /** @brief 调用表达式引用到的、带函数体定义的模板实例。 */
    struct TemplateInstanceRef
    {
        CXCursor    decl{};        ///< 实例声明游标
        CXCursor    inst_def{};    ///< 实例定义游标（恒非空）
        std::string inst_usr;      ///< 实例唯一编号
        CXCursor    primary_def{}; ///< 主模板定义（无定义取声明）
    };

    /**
     * @brief 把调用表达式引用的目标解析成带函数体定义的模板实例。
     *
     * @internal
     * 抽取层与分析层共用：目标须是函数或成员函数的实例、名字不属于运算符与实现
     * 内部前缀、且在本翻译单元有可见的函数体定义。没有函数体定义的仅声明实例
     * （如未触发实例化的形参默认实参）返回空，不入队也不参与实例记账。
     *
     * @param call 调用表达式游标。
     * @return 目标是带函数体定义的模板实例时返回实例身份；否则为空。
     */
    [[nodiscard]]
    auto template_instance_of(const CXCursor& call)
        -> std::optional<TemplateInstanceRef>
    {
        const CXCursor ref = referenced(call);
        if (is_null(ref))
        {
            return std::nullopt;
        }
        const CXCursorKind k = kind(ref);
        if (k != CXCursor_FunctionDecl && k != CXCursor_CXXMethod)
        {
            return std::nullopt;
        }
        if (is_ignored_callee_name(spelling(ref)))
        {
            return std::nullopt;
        }
        const CXCursor primary = primary_template_of(ref);
        if (is_null(primary) || equal_cursors(primary, ref))
        {
            return std::nullopt;
        }
        const CXCursor inst_def = resolve_definition(ref);
        if (is_null(inst_def))
        {
            return std::nullopt;
        }
        const std::string inst_usr = usr(inst_def);
        if (inst_usr.empty())
        {
            return std::nullopt;
        }
        CXCursor pdef = definition_of(primary);
        if (is_null(pdef))
        {
            pdef = primary;
        }
        return TemplateInstanceRef{
            .decl = ref,
            .inst_def = inst_def,
            .inst_usr = inst_usr,
            .primary_def = pdef};
    }

    /** @brief 单个翻译单元走查模板实例函数体的默认预算。 */
    inline constexpr std::size_t default_instance_body_budget = 2000;

    /**
     * @brief 读取单翻译单元走查模板实例函数体的预算（支持测试环境变量覆盖）。
     *
     * @internal
     * 环境变量显式设为 "0" 时表示零预算（全部实例截断，不走查函数体）；其余
     * 正整数交由 parse_bounded 解析，缺失或非法时回退默认预算。
     */
    [[nodiscard]]
    inline auto instance_body_budget() -> std::size_t
    {
        const std::optional<std::string> raw =
            cg::util::cstd::get_env("CCG_TEST_INST_BODY_BUDGET");
        if (raw == "0")
        {
            return 0;
        }
        const long long custom = cg::util::parse_bounded(raw, -1);
        if (custom > 0)
        {
            return static_cast<std::size_t>(custom);
        }
        return default_instance_body_budget;
    }

    /** @brief 共享广度优先走查器交给回调的一条模板实例。 */
    struct WalkedInstance
    {
        CXCursor    decl{};            ///< 实例声明游标
        CXCursor    inst_def{};        ///< 实例定义游标
        CXCursor    primary_def{};     ///< 主模板定义（无定义取声明）
        std::string inst_usr;          ///< 实例唯一编号
        std::string origin_file;       ///< 发现该实例的使用点所在原始文件路径
        bool        truncated = false; ///< 是否因预算用尽而跳过函数体走查
    };

    /** @brief 实例函数体内发现的一条调用表达式及其可选的下层项目实例身份。 */
    struct InstanceBodyCall
    {
        CXCursor                           call{};      ///< 调用表达式游标
        std::optional<TemplateInstanceRef> nested_inst; ///< 项目内下层实例
    };

    /** @brief 剥去隐式表达式包装与圆括号，取最内层真实表达式游标。 */
    [[nodiscard]]
    inline auto unwrap_expr(CXCursor cur) -> CXCursor
    {
        for (int depth = 0; depth < 16; ++depth)
        {
            const CXCursorKind k = kind(cur);
            if (k != CXCursor_UnexposedExpr && k != CXCursor_ParenExpr)
            {
                return cur;
            }
            CXCursor    only{};
            std::size_t count = 0;
            children(
                cur,
                [&](const CXCursor& ch) -> bool
                {
                    if (count == 0)
                    {
                        only = ch;
                    }
                    ++count;
                    return false;
                });
            if (count != 1)
            {
                return cur;
            }
            cur = only;
        }
        return cur;
    }

    /**
     * @brief 被调子式是否显式写了嵌套名限定符（ns:: / Base:: / ::）。
     *
     * @internal 抽取层与分析层共用同一判据：引用名范围差覆盖成员限定
     *           （p->Base::f() / Base::f() / T::f()）、全局限定（::fn）与
     *           命名空间限定；直接子游标的 NamespaceRef 覆盖依赖重载集（范围
     *           差对该形态失效）。不把 TypeRef / TemplateRef 计入子游标判据，
     *           避免把显式模板实参误判为限定调用。
     */
    [[nodiscard]]
    inline auto is_qualified_callee(const CXCursor& callee) -> bool
    {
        if (is_null(callee))
        {
            return false;
        }
        if (reference_name_includes_qualifier(callee))
        {
            return true;
        }
        bool found = false;
        children(
            callee,
            [&](const CXCursor& kid) -> bool
            {
                if (kind(kid) == CXCursor_NamespaceRef)
                {
                    found = true;
                }
                return false;
            });
        return found;
    }

    /**
     * @brief 调用表达式的被调子式是否带有显式作用域限定符。
     *
     * @internal 带作用域限定的虚方法调用（如 x.Base::f()、T::f()）在语义上
     *           静态绑定到目标方法，不走虚表动态派发；抽取层与分析层共用本
     *           判据，保持静态边与虚调用站点采集完全一致。
     */
    [[nodiscard]]
    inline auto is_qualified_call(const CXCursor& call) -> bool
    {
        const CXCursor first = first_direct_child(call);
        if (is_null(first))
        {
            return false;
        }
        return is_qualified_callee(unwrap_expr(first));
    }

    namespace detail
    {

        /** @brief 去重并把新发现的项目模板实例排入广度优先队尾。 */
        inline void enqueue_if_fresh(
            const TemplateInstanceRef&  ref,
            std::string_view            origin_file,
            const cg::util::StringSet&  pre_seen,
            cg::util::StringSet&        seen,
            std::deque<WalkedInstance>& queue)
        {
            if (pre_seen.contains(ref.inst_usr)
                || !seen.insert(ref.inst_usr).second)
            {
                return;
            }
            queue.push_back(
                WalkedInstance{
                    .decl = ref.decl,
                    .inst_def = ref.inst_def,
                    .primary_def = ref.primary_def,
                    .inst_usr = ref.inst_usr,
                    .origin_file = std::string{origin_file},
                    .truncated = false});
        }

    } // namespace detail

    /**
     * @brief 提取模板实例体内虚调用表达式接收者的静态记录声明游标。
     *
     * @internal
     * 抽取层与分析层共用，确保两层为同一模板虚调用点写出的静态接收者类型键
     * 严格一致。先剥离调用表达式首子，命中成员引用表达式且含接收者对象子式
     * 时先剥去隐式转换与括号包装（如未覆写虚方法继承自基类时插入的派生到基类
     * 隐式转换），再按真实接收者表达式类型取声明记录（覆盖值、引用、指针、
     * 智能指针重载箭头、工厂函数返回值等形态）；无对象子式的隐式 this 调用取
     * 当前实例定义所属记录；其余形态回退到被调虚方法的语义父记录。
     *
     * @param call       虚调用表达式游标。
     * @param inst_def   外围模板实例定义游标。
     * @param raw_callee 实例体中解析到的被调虚方法游标。
     * @return 接收者的静态记录声明游标；无法解析时为空游标。
     */
    [[nodiscard]]
    inline auto virtual_call_receiver_decl(
        const CXCursor& call,
        const CXCursor& inst_def,
        const CXCursor& raw_callee) -> CXCursor
    {
        const CXCursor callee_expr = unwrap_expr(first_direct_child(call));
        if (!is_null(callee_expr)
            && kind(callee_expr) == CXCursor_MemberRefExpr)
        {
            const CXCursor recv = unwrap_expr(first_direct_child(callee_expr));
            if (!is_null(recv))
            {
                const CXCursor decl = type_declaration(recv);
                if (!is_null(decl) && is_record_kind(kind(decl)))
                {
                    return decl;
                }
            }
            else if (!is_null(inst_def))
            {
                const CXCursor host = semantic_parent(inst_def);
                if (!is_null(host) && is_record_kind(kind(host)))
                {
                    return host;
                }
            }
        }
        const CXCursor owner = semantic_parent(raw_callee);
        if (!is_null(owner) && is_record_kind(kind(owner)))
        {
            return owner;
        }
        return CXCursor{};
    }

    /** @brief 归约到项目内的规范记录声明游标及其规范化文件路径。 */
    struct CanonicalProjectRecord
    {
        CXCursor    cursor{}; ///< 规范记录声明游标（类模板特化折回主模板定义）
        std::string file;     ///< 落在项目根内的规范化文件路径
    };

    /**
     * @brief 把记录声明游标归约到项目根内的规范记录声明。
     *
     * @internal
     * 抽取层与分析层共用，统一收口空游标与记录种类判定、类模板特化经
     * specialized_template 折回项目内主模板定义以及项目根归属检查，确保
     * 两层为同一模板虚调用点生成的静态接收者记录键严格一致。
     *
     * @param decl            待归约的记录声明游标。
     * @param project_file_of 接收游标源码位置，落在项目根内时返回规范化路径，
     *                        否则返回 std::nullopt。
     * @return 落在项目根内的规范记录声明与文件路径；不满足条件时返回空。
     */
    template <typename ProjectFileOf>
    [[nodiscard]]
    auto canonical_project_record_decl(
        const CXCursor& decl,
        ProjectFileOf&& project_file_of)
        -> std::optional<CanonicalProjectRecord>
    {
        if (is_null(decl) || !is_record_kind(kind(decl)))
        {
            return std::nullopt;
        }
        const CXCursor primary = specialized_template(decl);
        if (!is_null(primary))
        {
            const CXCursor pdef = definition_of(primary);
            if (!is_null(pdef) && is_record_kind(kind(pdef)))
            {
                if (std::optional<std::string> pfile =
                        project_file_of(location(pdef));
                    pfile.has_value())
                {
                    return CanonicalProjectRecord{
                        .cursor = pdef,
                        .file = std::move(*pfile)};
                }
            }
        }
        std::optional<std::string> file = project_file_of(location(decl));
        if (!file.has_value())
        {
            return std::nullopt;
        }
        return CanonicalProjectRecord{.cursor = decl, .file = std::move(*file)};
    }

    /**
     * @brief 声明是不是从模板的成员实例化出来的：类模板实例的成员、从模板
     *        的成员类实例化出来的类的成员都是；源码里写出来的声明不是。
     *
     * @internal 实例化出来的声明没有自己的源码位置，位置继承模板里那一份
     * 声明，走查器也只登记模板里写出来的那一份。判法：先看它的语义父有
     * 没有模板（clang_getSpecializedCursorTemplate 非空——实例才有，主模
     * 板、普通类、命名空间没有），有就沿着模板链逐层上剥，在每一层的直接
     * 孩子里找种类与位置都与这个声明相同的声明，找到与它不是同一个游标
     * 的那一份即是。源码里写出来的声明要么语义父没有模板（模板自己的成
     * 员），要么各层里同位置的那一份就是它自己（显式全特化的成员）。偏特
     * 化实例的成员只在偏特化模式那一层找得到，成员类模板的实例的成员要
     * 上剥两层才到写出来的那份，所以每层都要看，不能只看链的最上层。空
     * 游标按不是论。
     */
    [[nodiscard]]
    auto is_instantiated_member(const CXCursor& decl) -> bool
    {
        CXCursor owner = semantic_parent(decl);
        if (is_null(owner) || is_null(specialized_template(owner)))
        {
            return false; // 语义父不是实例：声明就是写出来的那一份
        }
        const CXCursorKind   k = kind(decl);
        const SourceLocation at = location(decl);
        bool                 found = false;
        for (int depth = 0; depth < 8; ++depth)
        {
            children(
                owner,
                [&](const CXCursor& member)
                {
                    if (kind(member) == k)
                    {
                        const SourceLocation here = location(member);
                        found = found
                                || (here.file == at.file && here.line == at.line
                                    && here.column == at.column
                                    && !equal_cursors(member, decl));
                    }
                    return false; // 只看直接孩子
                });
            if (found)
            {
                return true;
            }
            const CXCursor next = specialized_template(owner);
            if (is_null(next) || equal_cursors(next, owner))
            {
                break;
            }
            owner = next;
        }
        return false;
    }

    /**
     * @brief 严格两阶段广度优先走查单个翻译单元内的全部项目模板实例体。
     *
     * 先从翻译单元根游标出发，统一扫描全部项目文件内的调用表达式（含函数体、
     * 全局变量与静态成员初始化、类成员默认初始化器、形参默认实参、匿名函数体
     * 等），把发现的项目模板实例按源码先后次序入队，只入队不排空；种子收齐后
     * 按先进先出次序逐层排空队列，在单翻译单元预算内走查每个实例的函数体，并
     * 将体内发现的下层项目模板实例追加到队尾；预算用尽后余下实例以
     * truncated = true 交给 on_instance 而不再走查函数体。
     *
     * @param tu_root           翻译单元根游标。
     * @param pre_seen          外部已登记的实例唯一编号集合（跳过且不占预算）。
     * @param should_enter_file 判定种子扫描是否下潜该原始文件路径的子树。
     * @param in_project        判定主模板定义游标是否落在项目根内。
     * @param on_instance       队列弹出每条实例时触发（无论是否截断）。
     * @param on_body_call      走查未截断实例体时对每个调用表达式触发。
     */
    template <
        typename ShouldEnterFile,
        typename InProject,
        typename OnInstance,
        typename OnBodyCall>
    void walk_template_instances(
        const CXCursor&            tu_root,
        const cg::util::StringSet& pre_seen,
        ShouldEnterFile&&          should_enter_file,
        InProject&&                in_project,
        OnInstance&&               on_instance,
        OnBodyCall&&               on_body_call)
    {
        cg::util::StringSet        seen;
        std::deque<WalkedInstance> queue;
        cg::util::StringMap<bool>  file_allowed;

        // 先收集同源使用点种子（只入队不排空，保证严格广度优先）。
        children(
            tu_root,
            [&](const CXCursor& ch) -> bool
            {
                const SourceLocation loc = location(ch);
                if (!loc.file.empty())
                {
                    auto [it, fresh] =
                        file_allowed.try_emplace(loc.file, false);
                    if (fresh)
                    {
                        it->second = should_enter_file(loc.file);
                    }
                    if (!it->second)
                    {
                        return false;
                    }
                }
                if (kind(ch) == CXCursor_CallExpr)
                {
                    if (const auto ref = template_instance_of(ch);
                        ref.has_value() && in_project(ref->primary_def))
                    {
                        detail::enqueue_if_fresh(
                            *ref,
                            loc.file,
                            pre_seen,
                            seen,
                            queue);
                    }
                }
                return true;
            });

        // 种子收齐后按先进先出广度优先逐层排空队列。
        const std::size_t budget = instance_body_budget();
        std::size_t       walked = 0;
        while (!queue.empty())
        {
            WalkedInstance current = std::move(queue.front());
            queue.pop_front();
            current.truncated = walked >= budget;
            if (!current.truncated)
            {
                ++walked;
            }
            on_instance(current);
            if (current.truncated)
            {
                continue;
            }
            children(
                current.inst_def,
                [&](const CXCursor& ch) -> bool
                {
                    const CXCursorKind ck = kind(ch);
                    if (is_callable_decl_kind(ck))
                    {
                        return false; // 嵌套局部类方法等不属于本主模板体
                    }
                    if (ck == CXCursor_CallExpr)
                    {
                        std::optional<TemplateInstanceRef> nested =
                            template_instance_of(ch);
                        if (nested.has_value()
                            && in_project(nested->primary_def))
                        {
                            detail::enqueue_if_fresh(
                                *nested,
                                current.origin_file,
                                pre_seen,
                                seen,
                                queue);
                        }
                        else
                        {
                            nested.reset();
                        }
                        on_body_call(
                            current,
                            InstanceBodyCall{
                                .call = ch,
                                .nested_inst = std::move(nested)});
                    }
                    return true;
                });
        }
    }

} // namespace cg::clang
