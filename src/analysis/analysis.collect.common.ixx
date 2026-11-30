/**
 * @module cg.analysis.collect.common
 *
 * @brief 采集器家族的公共辅助：收集选项 CollectOptions，以及细节命名空间里
 *        被各层走查器共用的自由函数（游标种类、路径根与拼写、名字与作用域、
 *        子节点遍历、函数键）、三张常量表与采集用的记录结构体。
 */
export module cg.analysis.collect.common;

import std;
import cg.util;
import cg.util.cstd;
import cg.clang;
import cg.analysis.model;

export namespace cg::analysis
{
    /** @brief 收集选项：项目根与编译数据库教授的路径拼写。 */
    struct CollectOptions
    {
        std::vector<std::string> roots;
        std::vector<std::string> spellings;
        /**
         * @brief 生成区目录前缀（cdb 子树，路径小写规范化形态）；空 = 不降级。
         *
         * @internal 预留：透传包装登记在该子树内跳过（防生成代码膨胀：
         *           生成区符号海量而查询价值趋零，登记收益不抵膨胀）；由 cli
         * 层从 profile 的 compile_commands 路径推导后传入，本环默认空 =
         * 全登记。
         */
        std::string generated_root;
    };

    namespace collect_detail
    {
        using ::CXCursor;
        using ::CXCursorKind;

        [[nodiscard]]
        inline auto is_record_kind(CXCursorKind k) -> bool
        {
            switch (k)
            {
            case CXCursor_ClassDecl:
            case CXCursor_StructDecl:
            case CXCursor_UnionDecl:
            case CXCursor_ClassTemplate:
            case CXCursor_ClassTemplatePartialSpecialization:
                return true;
            default:
                return false;
            }
        }

        [[nodiscard]]
        inline auto is_scope_kind(CXCursorKind k) -> bool
        {
            return is_record_kind(k) || k == CXCursor_EnumDecl;
        }

        /**
         * @brief std 容器名单（已批第三类：与 dlopen 系统名单同级的工具链
         *        常量）。容器元素槽的激活面：变量声明类型是本表内类模板
         *        特化且元素类型可解析为项目内记录，才建 "#elem:" 槽。
         */
        inline constexpr std::string_view STD_CONTAINERS[] = {
            "vector",
            "list",
            "forward_list",
            "deque",
            "set",
            "multiset",
            "map",
            "multimap",
            "unordered_set",
            "unordered_multiset",
            "unordered_map",
            "unordered_multimap",
            "queue",
            "stack",
            "priority_queue",
            "array",
            "flat_set",
            "flat_multiset",
            "flat_map",
            "flat_multimap"};

        /** @brief 容器写集方法表（写期动态证据的采集面）。 */
        inline constexpr std::string_view CONTAINER_WRITES[] = {
            "push_back",
            "emplace_back",
            "push_front",
            "push",
            "insert",
            "emplace",
            "emplace_hint",
            "assign"};

        /** @brief 迭代器工厂方法名（assign 区间拷贝形态的识别面）。 */
        inline constexpr std::string_view ITERATOR_FACTORIES[] = {
            "begin",
            "cbegin",
            "rbegin",
            "crbegin",
            "end",
            "cend",
            "rend",
            "crend"};

        [[nodiscard]]
        inline auto fold_eq(char a, char b) -> bool
        {
            return a == b
                   || cg::util::ascii_lower_char(a)
                          == cg::util::ascii_lower_char(b);
        }

        [[nodiscard]]
        inline auto under_roots(
            const std::string&    file,
            const CollectOptions& opt) -> bool
        {
            if (file.empty())
            {
                return false;
            }
            for (const std::string& root : opt.roots)
            {
                if (root.empty())
                {
                    continue;
                }
                if (file == root)
                {
                    return true;
                }
                if (file.starts_with(root)
                    && (root.back() == '/' || file[root.size()] == '/'))
                {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]]
        inline auto anchored_at_spelling(
            std::string           canonical,
            const CollectOptions& opt) -> std::string
        {
            for (const std::string& taught : opt.spellings)
            {
                if (taught.empty() || canonical.size() < taught.size())
                {
                    continue;
                }
                bool under = true;
                for (std::size_t i = 0; i < taught.size() && under; ++i)
                {
                    under = fold_eq(taught[i], canonical[i]);
                }
                if (under
                    && (canonical.size() == taught.size()
                        || taught.back() == '/'
                        || canonical[taught.size()] == '/'))
                {
                    canonical.replace(0, taught.size(), taught);
                    return canonical;
                }
            }
            return canonical;
        }

        [[nodiscard]]
        inline auto ns_path_of(const CXCursor& c) -> std::string
        {
            std::vector<std::string> parts;
            CXCursor                 p = cg::clang::semantic_parent(c);
            while (!cg::clang::is_null(p))
            {
                const CXCursorKind pk = cg::clang::kind(p);
                if (pk == CXCursor_Namespace)
                {
                    const std::string name = cg::clang::spelling(p);
                    if (!name.empty())
                    {
                        parts.push_back(name);
                    }
                }
                else if (!is_scope_kind(pk))
                {
                    break;
                }
                p = cg::clang::semantic_parent(p);
            }
            std::ranges::reverse(parts);
            std::string out;
            for (const std::string& part : parts)
            {
                if (!out.empty())
                {
                    out += "::";
                }
                out += part;
            }
            return out;
        }

        [[nodiscard]]
        inline auto scope_of(const CXCursor& c) -> std::string
        {
            std::vector<std::string> parts;
            CXCursor                 p = cg::clang::semantic_parent(c);
            while (!cg::clang::is_null(p))
            {
                const CXCursorKind k = cg::clang::kind(p);
                if (k == CXCursor_Namespace)
                {
                    const std::string name = cg::clang::spelling(p);
                    if (!name.empty())
                    {
                        parts.push_back(name);
                    }
                }
                else if (is_scope_kind(k))
                {
                    parts.push_back(cg::clang::spelling(p));
                }
                else
                {
                    break;
                }
                p = cg::clang::semantic_parent(p);
            }
            std::ranges::reverse(parts);
            std::string out;
            for (const std::string& part : parts)
            {
                if (!out.empty())
                {
                    out += "::";
                }
                out += part;
            }
            return out;
        }

        [[nodiscard]]
        inline auto parent_record_name(const CXCursor& c) -> std::string
        {
            const CXCursor p = cg::clang::semantic_parent(c);
            if (cg::clang::is_null(p) || !is_scope_kind(cg::clang::kind(p)))
            {
                return {};
            }
            return cg::clang::spelling(p);
        }

        /** @brief 一个表达式的直接子游标列表。 */
        [[nodiscard]]
        inline auto direct_children(const CXCursor& c) -> std::vector<CXCursor>
        {
            std::vector<CXCursor> out;
            cg::clang::children(
                c,
                [&](const CXCursor& ch)
                {
                    out.push_back(ch);
                    return false;
                });
            return out;
        }

        /**
         * @brief 红形状开关：物化子节点列表（对照与红绿测量用）。
         *
         * @internal CCG_TEST_COLLECT_MATERIALIZE=1 时 for_each_child 退回
         *           direct_children 物化形态，与改造前逐位等价；函数级 static
         *           求值一次（改环境变量需重启进程）。默认关闭，生产零行为。
         */
        [[nodiscard]]
        inline bool children_materialized_for_test()
        {
            static const bool on =
                cg::util::cstd::get_env("CCG_TEST_COLLECT_MATERIALIZE")
                    .has_value();
            return on;
        }

        /**
         * @brief 子节点是否非空（回调式，零物化）。
         *
         * @internal 与 direct_children().empty() 等价：引擎子链追逐一遍即出，
         *           省掉堆列表。空探针调用点专用。
         */
        [[nodiscard]]
        inline auto has_direct_child(const CXCursor& c) -> bool
        {
            bool any = false;
            cg::clang::children(
                c,
                [&](const CXCursor&)
                {
                    any = true;
                    return false;
                });
            return any;
        }

        /**
         * @brief 回调式流式子节点遍历（"单遍顺序看"的调用点专用）。
         *
         * @internal 与 direct_children + 逐元素循环等价（子节点序即引擎遍历
         *           序），只是省掉每节点一次的堆列表物化——分配器开销与搬运
         *           带宽归零，引擎侧子链追逐两种方式相同。需要随机访问（下标
         *           /首尾/内部搜索）或"要看两遍/找到即停"的调用点保持
         *           direct_children 列表现状（宽口径保留，逐调用点核对过）。
         *           回调返回 false 与范本
         *           （extract.visitor walk_children / capi children）一致：只下
         *           潜一层，调用点需要时自行再调。异常穿越蹦床裸转发——与
         *           抽取侧同险同命。CCG_TEST_COLLECT_MATERIALIZE=1 时退回物化
         *           形态（对照与红绿测量的红形状开关；改环境变量需重启进程）。
         */
        template <typename Fn>
        inline void for_each_child(const CXCursor& c, Fn&& fn)
        {
            if (children_materialized_for_test())
            {
                for (const CXCursor& ch : direct_children(c))
                {
                    fn(ch);
                }
                return;
            }
            cg::clang::children(
                c,
                [&](const CXCursor& ch)
                {
                    fn(ch);
                    return false;
                });
        }

        /**
         * @brief 函数游标的 kind 拼写（unique_key 的第一段）。
         */
        [[nodiscard]]
        inline auto function_kind_of(const CXCursor& c) -> std::string_view
        {
            switch (cg::clang::kind(c))
            {
            case CXCursor_Constructor:
                return "constructor";
            case CXCursor_Destructor:
                return "destructor";
            case CXCursor_CXXMethod:
                return "method";
            default:
                return parent_record_name(c).empty() ? "function" : "method";
            }
        }

        /** @brief 函数形游标的 unique_key（与 cg.extract 逐字节一致）。 */
        [[nodiscard]]
        inline auto function_key_of(const CXCursor& c, const std::string& file)
            -> std::string
        {
            const std::vector<std::string> params =
                cg::clang::arg_type_spellings(c);
            return make_function_key(
                function_kind_of(c),
                scope_of(c),
                cg::clang::spelling(c),
                file,
                sig_hash_of(params),
                cg::clang::is_const_method(c));
        }

        struct Ctx
        {
            std::string fn_key;
            /** @brief 当前函数所属记录（字段流线索的所有者）；自由函数为空。 */
            std::string record_key;
            int         param_index = 0;
            /**
             * @brief 当前函数的声明游标（形参直配消费用；lambda 体内等
             *        借用外层函数语境时指向外层）。
             */
            CXCursor fn_decl{};
        };

        /**
         * @brief 出参包装类判据的命中描述（槽位映射供派发管线消费）。
         */
        struct OutparamWrapper
        {
            /** @brief 绑定的 own 模板形参下标 i（canonical
             * type-parameter-0-`<i>`）。 */
            int template_index = -1;
            /** @brief 绑定构造的第 pos 个形参 = 调用点第 pos 个实参（T** 槽）。
             */
            int ctor_param_pos = -1;
            /** @brief 存储字段名。 */
            std::string field;
            /** @brief 写回方法名。 */
            std::string writeback;
        };

        /**
         * @brief 出参包装类的构造函数里绑定 own 模板形参的形参（T** 形参）。
         */
        struct OutparamCtorBinding
        {
            /** @brief 绑定的 own 模板形参下标。 */
            int index;
            /** @brief 构造函数形参位置（只数形参声明）。 */
            int pos;
        };

        /** @brief 成员链比对判据的结论。 */
        enum class AddressofChain : std::uint8_t
        {
            Tie = 0,       // 两链字段声明全等（放行）
            Reject = 1,    // 存在可解析的不等段（拒）
            Uncertain = 2, // 任一段解析失败（降级；两侧同失败绝不判 tie）
        };

        /** @brief 壳直属 T* 存储字段位（own 形参下标 + 字段名）。 */
        struct ShellTpField
        {
            int         tp_index = -1;
            std::string field_name;
        };

        /** @brief 取址方法判据结果：四条件通过（有值）时携带成员链比对结论。
         */
        struct AddressofMethod
        {
            AddressofChain chain = AddressofChain::Uncertain;
        };

        /**
         * @brief 函数内出参壳绑定（自定义包装句柄形态：构造登记出参槽，Set
         * 写回）。
         *
         * @internal key = (fn_key, 壳变量名)；value 的 owner_key/var_name 是被
         * 绑定的 T** 槽（函数域变量或字段槽），writeback 是出参包装类判据
         * 识别出的写回方法名（出参写回需变量一致与方法名双闸校验）。
         */
        struct OutparamBinding
        {
            std::string owner_key;
            std::string var_name;
            std::string writeback;
        };

        /** @brief 成员链的一段：字段/变量声明身份（或未解析占位）。 */
        struct ChainSegment
        {
            bool resolved = false;
            /** @brief FieldDecl 为 true；VarDecl（静态成员/局部静态）为 false。
             */
            bool        is_field = false;
            std::string usr;
        };

        /** @brief return 表达式的成员访问链（基表达式在前）。 */
        struct MemberChain
        {
            std::vector<ChainSegment> segments;
            /** @brief 每段解析且终止于隐式 this（判 tie 的必要条件）。 */
            bool complete = false;
        };

        /** @brief 单 TU 界外实例化 invoke 采集上限（门控；超限停止并外露）。
         */
        inline constexpr std::size_t EXT_INVOKE_BUDGET = 2000;

    } // namespace collect_detail

} // namespace cg::analysis
