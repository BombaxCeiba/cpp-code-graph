/**
 * @module cg.extract.visitor.base
 *
 * @brief 走查器继承链的链头。类 WalkerBase 放走查器的数据成员、嵌套类型、
 *        构造函数，以及被多层共用的小函数。
 */
export module cg.extract.visitor.base;

import std;
import cg.util;
import cg.util.cstd;
import cg.clang.capi.model;
import cg.clang.capi.cursor;
import cg.clang.capi.type;
import cg.clang.capi.instwalk;
import cg.extract.model;
import cg.extract.visitor.common;

export namespace cg::extract
{

    namespace detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct WalkerBase
        {
            const ExtractOptions&    opt;
            cg::util::PathCaseCache& case_cache; // 调用方持有，每工人一个
            TuExtract                out;
            cg::util::StringSet      keys_seen;
            cg::util::StringSet      dependent_sites_seen;
            /** @brief
             * 主模板依赖调用站点的源文字与未解析原因（供实例证据携带）。 */
            struct DependentSiteMeta
            {
                std::string          callee_text;
                UnresolvedCallReason reason =
                    UnresolvedCallReason::DependentUninstantiated;
            };
            /** @brief 主模板体中发射出的依赖调用站点表（src|file|line|col ->
             * 元信息）。 */
            cg::util::StringMap<DependentSiteMeta> dependent_call_sites_;

            /** @brief
             * 头缓存分区回放已登记的实例唯一编号（共享走查器跳过且不占预算）。
             */
            cg::util::StringSet replayed_inst_usrs_;
            /** @brief 实例唯一编号到可读写法的缓存（每个实例只构造一次）。 */
            cg::util::StringMap<std::string> inst_display_of_;

            /**
             * @brief 头缓存查询桥（nullptr = 缓存关闭，逐字节走旧路径）。
             *
             * @internal 非空时 visit() 对每个游标先做归属文件判定：非主
             * 文件且缓存命中 → 整分区回放一次、后续该文件子树全部跳过。
             * 游标按词法序走查且产物归属与游标位置同文件（类外定义、宏
             * 展开游标都在各自词法位置成游标），故「首遇该文件的游标处
             * 回放全量分区 + 跳过该文件全部子树」与逐游标走查产出同一
             * 行集与同序发射。
             */
            const HeadCacheBridge* bridge_ = nullptr;

            /**
             * @internal 归属文件的三态缓存（原始拼写 → 状态+规范化路径），
             * 每游标一次查表：0=未决（触发一次定位+缓存查询），1=已回放
             * （跳过），2=主文件/未命中（照常走查）。normed 兼作当前发射
             * 区标注（符号的发射区=发射游标所在文件，可与归属文件不同）。
             */
            struct FileState
            {
                std::string   normed;
                unsigned char state = 0;
            };
            cg::util::StringMap<FileState> file_skip_;
            /** @internal 当前发射区（最近一次 visit 解析的游标文件）。 */
            std::string cur_region_;

            /**
             * @brief 已解析调用站点的首次目击：调用游标的列加上已发射边记录
             *        的下标，让后续同键目击把书写重复折叠进 `occurrences`
             *        而不重复发射。
             */
            struct SiteSight
            {
                unsigned    col = 0;
                std::size_t edge = 0;
            };
            cg::util::StringMap<SiteSight> call_sites;
            /**
             * @internal 目标在项目根之外而没有发边的调用站点，按与
             *           call_sites 同一个键各记一次：成员调用会走查到调用表
             *           达式与成员引用两个游标，丢弃只按站点行计一次。
             */
            cg::util::StringSet dropped_call_sites;

            cg::util::StringMap<std::string> path_cache_;

            WalkerBase(const ExtractOptions& o, cg::util::PathCaseCache& cases)
                : opt(o), case_cache(cases)
            {
            }

            /** @brief 依赖调用站点的统一对位键（src_key|file|line|col）。 */
            [[nodiscard]]
            static auto dependent_site_id(
                std::string_view src_key,
                std::string_view file,
                int              line,
                int              col) -> std::string
            {
                return std::format("{}|{}|{}|{}", src_key, file, line, col);
            }

            /**
             * @brief 登记依赖调用站点及其回退元信息，并返回是否为首次目击。
             *
             * @param src_key     主模板函数唯一键。
             * @param callee_name 依赖调用目标源文字。
             * @param file        调用站点规范化路径。
             * @param line        调用站点行号。
             * @param col         调用站点列号。
             * @param reason      未解析原因分类。
             * @return 首次目击该 (src, name, file, line, col) 时返回 true。
             *
             * @internal 同时维护主走查去重集与实例证据对位元信息表，供主走查与
             *           头缓存分区回放共用，消除重复拼键与双表维护。
             */
            auto register_dependent_site(
                std::string_view     src_key,
                std::string_view     callee_name,
                std::string_view     file,
                int                  line,
                int                  col,
                UnresolvedCallReason reason) -> bool
            {
                const bool fresh = dependent_sites_seen
                                       .insert(
                                           std::format(
                                               "{}|{}|{}|{}|{}",
                                               src_key,
                                               callee_name,
                                               file,
                                               line,
                                               col))
                                       .second;
                dependent_call_sites_.try_emplace(
                    dependent_site_id(src_key, file, line, col),
                    DependentSiteMeta{
                        .callee_text = std::string{callee_name},
                        .reason = reason});
                return fresh;
            }

            /**
             * @brief 构造可调用游标的基础符号骨架（种类、名称、骨架签名哈希与
             *        const 成员属性），供主函数符号发射与唯一键纯计算共用。
             *
             * @param fn   函数、成员函数、构造/析构或函数模板游标。
             * @param loc  游标源位置。
             * @param file 该游标所在文件的规范化路径。
             */
            [[nodiscard]]
            auto base_function_symbol(
                const CXCursor&                  fn,
                const cg::clang::SourceLocation& loc,
                const std::string&               file) -> SymbolRec;

            /**
             * @brief 计算函数类游标的 unique_key（与 Walker::function_of
             * 同口径）。
             *
             * @param fn   函数、成员函数或函数模板定义游标。
             * @param file 该游标所在文件的规范化路径。
             */
            [[nodiscard]]
            auto function_unique_key(
                const CXCursor&    fn,
                const std::string& file) -> std::string;

            /**
             * @brief 构造模板实例的可读写法（带类模板与函数模板实参）。
             *
             * @internal 同一实例在一个翻译单元内只构造一次，之后按唯一编号
             *           取用。
             *
             * @param inst     模板实例游标。
             * @param inst_usr 实例唯一编号。
             * @return 如 "blend<int>"、"Box<int>::plain_member"、
             *         "ns::Box<int>::tmpl_member<double>"。
             */
            [[nodiscard]]
            auto instance_display_of(
                const CXCursor&  inst,
                std::string_view inst_usr) -> std::string;

            /**
             * @internal 卫生计数器的头缓存按文件拆账（缓存关闭时只走聚合
             * 计数，零额外开销）：external=false 记 external_dropped。
             */
            void note_drop(const cg::clang::SourceLocation& loc, bool oper);

            void note_drop(const std::string& file, bool oper);

            /**
             * @brief
             * 原始路径拼写的磁盘规范化、数据库拼写锚定身份（按原始拼写缓存）。
             */
            [[nodiscard]]
            std::string norm_raw(std::string_view raw);

            /**
             * @brief 游标位置的磁盘规范化、数据库拼写锚定身份（走查的唯一
             *        拼写接缝——见细节命名空间的 normalized()）。
             *
             * @internal 按原始拼写缓存：一个翻译单元会重访每个头很多次。
             */
            [[nodiscard]]
            std::string norm(const cg::clang::SourceLocation& loc);

            /**
             * @brief 推入一个符号，除非其键已在本翻译单元产出过；两种情况都
             *        返回键（边端点可能引用它）。
             */
            std::string push_symbol(SymbolRec s);

            /**
             * @brief 符号发射的公共骨架：kind 与 ns/scope/parent/位置四件套。
             *
             * @internal
             * 九个发射点（record/function/field/var/enum/enum_constant/
             * alias/实例基类登记/friend 探针）的公共字段填充收口于此；name 留给
             * 调用方（记录用 display_name_of、其余用 spelling——两者的名字口径
             * 不同），种类特有字段（flags/param_types 等）同样由调用方补齐。
             */
            [[nodiscard]]
            auto base_symbol(
                const CXCursor&                  c,
                SymKind                          kind,
                const cg::clang::SourceLocation& loc,
                const std::string&               file) -> SymbolRec;

            /**
             * @brief 构造类型别名或枚举声明的符号记录：位置与作用域四件套
             *        之外，名字取拼写。
             *
             * @internal 登记符号与算键都走这一个函数：别名边指向另一个
             * 别名或枚举时写的精确键，与那个符号入库时的键出自同一份构
             * 造。记录不走它——记录登记时取显示名（特化要接回实参）。
             * 拿它算键时交给它的声明得是走查器登记的那一份，前提写在
             * symbol_key_of 那里。
             */
            [[nodiscard]]
            auto base_type_symbol(
                const CXCursor&                  c,
                SymKind                          kind,
                const cg::clang::SourceLocation& loc,
                const std::string&               file) -> SymbolRec;

            /**
             * @brief 把项目内记录声明游标规范为与分析层同源的记录唯一键
             *        （类模板特化折回项目内主模板定义；普通类优先取定义位置）。
             */
            [[nodiscard]]
            auto record_key_of_decl(const CXCursor& decl) -> std::string;

            /**
             * @brief 声明游标按某种符号类别入库时的唯一键（别名与枚举用）。
             *
             * @internal 走 base_type_symbol，与走查器登记那个符号是同一份
             * 构造。前提是交给它的声明就是走查器登记的那一份：从模板的
             * 成员实例化出来的声明（类模板实例的成员）不走查登记，登记的
             * 是模板里那一份，对实例里的成员算出的键与库里的键不同——这种
             * 目标在别名边里由 is_instantiated_member 先行排除，不交给
             * 这里。
             */
            [[nodiscard]]
            auto symbol_key_of(const CXCursor& decl, SymKind kind)
                -> std::string;

            /**
             * @brief 在项目允许清单与主模板折叠策略下，把一个类型所指的声明
             *        游标解析为边终点：使用边来自声明类型走查，类型别名边来
             *        自别名底层类型所指的声明。两种边共用这一份目标认定。
             *
             * @internal
             * 记录：与 extends 相同的存储立场——根内已定义主模板的特化（隐式
             * 或显式）落到主模板的节点，因为那是符号侧铸造的唯一节点。外部
             * 记录（std、系统头）完全不产边——std 类型是文档化的 USES 非目标
             * （其定义在索引根之外）；作为外部模板实参嵌套的项目类型仍会浮
             * 出，因为类型走查会递归进实参。定义在本翻译单元不可见的项目前
             * 向声明延迟到名字解析（定义活在另一个翻译单元的解析里）。特化：
             * 折叠到主模板，绝不信任特化游标自己的位置（隐式实例化携带使用
             * 点位置，会键落空）。
             * 另一个别名与枚举：只有类型别名边会把这两种目标交进来（使用边
             * 的类型走查把别名规范到背后的记录、不收枚举），声明在项目根之内
             * 才有节点。别名声明自身就是定义，直接写精确键；枚举看得到定义写
             * 精确键，项目内只有前置声明才按名延迟。精确键与目标入库的键逐
             * 字相同，前提是交进来的声明就是走查器登记的那一份——从模板的成
             * 员实例化出来的声明（类模板实例的成员）登记的是模板里那一份，
             * 这种目标由别名边先行排除（见 alias_of），到不了这里。
             */
            [[nodiscard]]
            bool uses_dst_of(const CXCursor& decl, EdgeDst& dst);

            /**
             * @brief 为 `c` 的声明类型引用的每个项目记录发射一条 USES 边
             *        （字段、参数、返回类型、局部量、命名空间作用域变量）。
             *
             * @internal
             * src_key 是拥有该声明的符号——字段或变量本身；参数、返回类型与
             * 局部量则是外围函数。站点身份是声明游标的位置，因此同一行上多个
             * 同类型参数的出现次数折叠与书写的调用重复完全一致。字段的声明
             * 类型引用记录：字段拥有 USES 边，因此记录级影响面会列出字段本身。
             */
            void uses_edges_of(
                const CXCursor&    c,
                const std::string& src_key,
                std::uint32_t      site_bits);
        };

        inline void WalkerBase::note_drop(
            const cg::clang::SourceLocation& loc,
            bool                             oper)
        {
            if (oper)
            {
                ++out.operator_dropped;
            }
            else
            {
                ++out.external_dropped;
            }
            if (bridge_ != nullptr)
            {
                auto& d = out.dropped_by_file[norm(loc)];
                if (oper)
                {
                    ++d.second;
                }
                else
                {
                    ++d.first;
                }
            }
        }

        inline void WalkerBase::note_drop(const std::string& file, bool oper)
        {
            if (oper)
            {
                ++out.operator_dropped;
            }
            else
            {
                ++out.external_dropped;
            }
            if (bridge_ != nullptr)
            {
                auto& d = out.dropped_by_file[file];
                if (oper)
                {
                    ++d.second;
                }
                else
                {
                    ++d.first;
                }
            }
        }

        inline std::string WalkerBase::norm_raw(std::string_view raw)
        {
            if (const auto hit = path_cache_.find(raw);
                hit != path_cache_.end())
            {
                return hit->second;
            }
            std::string normed = normalized(
                cg::clang::SourceLocation{.file = std::string{raw}},
                opt,
                case_cache);
            path_cache_.emplace(std::string{raw}, normed);
            return normed;
        }

        inline std::string WalkerBase::norm(
            const cg::clang::SourceLocation& loc)
        {
            return norm_raw(loc.file);
        }

        inline std::string WalkerBase::push_symbol(SymbolRec s)
        {
            s.unique_key = make_unique_key(s);
            const std::string key = s.unique_key;
            if (keys_seen.insert(key).second)
            {
                out.symbols.push_back(std::move(s));
                if (bridge_ != nullptr)
                {
                    out.symbol_regions.push_back(cur_region_);
                }
            }
            return key;
        }

        inline auto WalkerBase::base_symbol(
            const CXCursor&                  c,
            SymKind                          kind,
            const cg::clang::SourceLocation& loc,
            const std::string&               file) -> SymbolRec
        {
            SymbolRec s;
            s.kind = kind;
            s.ns = ns_path_of(c);
            s.scope = scope_of(c);
            s.parent = parent_record_name(c);
            s.file = file;
            s.line = static_cast<int>(loc.line);
            s.col = static_cast<int>(loc.column);
            return s;
        }

        inline auto WalkerBase::base_type_symbol(
            const CXCursor&                  c,
            SymKind                          kind,
            const cg::clang::SourceLocation& loc,
            const std::string&               file) -> SymbolRec
        {
            SymbolRec s = base_symbol(c, kind, loc, file);
            s.name = cg::clang::spelling(c);
            return s;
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

        inline auto WalkerBase::symbol_key_of(
            const CXCursor& decl,
            SymKind         kind) -> std::string
        {
            const cg::clang::SourceLocation at = cg::clang::location(decl);
            return make_unique_key(base_type_symbol(decl, kind, at, norm(at)));
        }

        inline bool WalkerBase::uses_dst_of(const CXCursor& decl, EdgeDst& dst)
        {
            switch (cg::clang::kind(decl))
            {
            case CXCursor_TypedefDecl:
            case CXCursor_TypeAliasDecl:
                // 另一个别名：声明自身就是定义，声明在项目根内才有节点。
                if (!under_roots(norm(cg::clang::location(decl)), opt))
                {
                    return false;
                }
                dst.key = symbol_key_of(decl, SymKind::TypeAlias);
                dst.is_key = true;
                return true;
            case CXCursor_EnumDecl:
            {
                const CXCursor def = cg::clang::definition_of(decl);
                if (!cg::clang::is_null(def)
                    && under_roots(norm(cg::clang::location(def)), opt))
                {
                    dst.key = symbol_key_of(def, SymKind::Enumeration);
                    dst.is_key = true;
                    return true;
                }
                if (under_roots(norm(cg::clang::location(decl)), opt))
                {
                    dst.meta = type_callee_meta(decl, SymKind::Enumeration);
                    dst.is_key = false;
                    return true; // 项目内只有前置声明的枚举：按名延迟
                }
                return false;
            }
            default:
                break;
            }
            const CXCursor prim = cg::clang::specialized_template(decl);
            if (!cg::clang::is_null(prim))
            {
                const CXCursor pdef = cg::clang::definition_of(prim);
                if (cg::clang::is_null(pdef)
                    || !cg::clang::is_record_kind(cg::clang::kind(pdef))
                    || !under_roots(norm(cg::clang::location(pdef)), opt))
                {
                    return false; // 外部/未定义主模板：无项目节点
                }
                dst.key = make_record_key(
                    scope_of(pdef),
                    display_name_of(pdef),
                    norm(cg::clang::location(pdef)));
                dst.is_key = true;
                return true;
            }
            const CXCursor def = cg::clang::definition_of(decl);
            if (!cg::clang::is_null(def)
                && cg::clang::is_record_kind(cg::clang::kind(def))
                && under_roots(norm(cg::clang::location(def)), opt))
            {
                const std::string name = display_name_of(def);
                if (name.starts_with("(lambda at "))
                {
                    return false; // 匿名函数闭包类不发射记录符号，不产悬空 uses
                                  // 边
                }
                dst.key = make_record_key(
                    scope_of(def),
                    name,
                    norm(cg::clang::location(def)));
                dst.is_key = true;
                return true;
            }
            if (cg::clang::is_record_kind(cg::clang::kind(decl))
                && under_roots(norm(cg::clang::location(decl)), opt))
            {
                dst.meta = type_callee_meta(decl, SymKind::Record);
                dst.is_key = false;
                return true; // 项目前向声明：按名延迟
            }
            return false; // 外部类型（std/系统）：不产边
        }

        inline void WalkerBase::uses_edges_of(
            const CXCursor&    c,
            const std::string& src_key,
            std::uint32_t      site_bits)
        {
            if (src_key.empty())
            {
                return;
            }
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            // 环境开关函数级求值一次（record_of 同款写法）：热路径上每条
            // uses 边一次系统调用是纯重复付费。
            static const bool DEBUG =
                cg::util::cstd::get_env("CCG_DEBUG_USES").has_value();
            for (const CXCursor& decl :
                 cg::clang::declared_type_record_decls(c))
            {
                EdgeDst dst;
                if (DEBUG)
                {
                    std::println(
                        std::cerr,
                        "USES site {}:{} owner=[{}] type=[{}]"
                        " target=[{}] -> {}",
                        file,
                        loc.line,
                        src_key,
                        cg::clang::type_spelling(c),
                        cg::clang::spelling(decl),
                        uses_dst_of(decl, dst) ? "edge" : "drop");
                }
                if (!uses_dst_of(decl, dst))
                {
                    continue;
                }
                EdgeRec e;
                e.src_key = src_key;
                e.dst = dst;
                e.kind = EdgeKind::Uses;
                e.site_file = file;
                e.site_line = static_cast<int>(loc.line);
                e.attrs = site_bits;
                out.edges.push_back(std::move(e));
            }
        }

        inline auto WalkerBase::base_function_symbol(
            const CXCursor&                  fn,
            const cg::clang::SourceLocation& loc,
            const std::string&               file) -> SymbolRec
        {
            const CXCursorKind k = cg::clang::kind(fn);
            SymKind            kind = SymKind::Function;
            switch (k)
            {
            case CXCursor_Constructor:
                kind = SymKind::Constructor;
                break;
            case CXCursor_Destructor:
                kind = SymKind::Destructor;
                break;
            case CXCursor_CXXMethod:
                kind = SymKind::Method;
                break;
            default:
                kind = parent_record_name(fn).empty() ? SymKind::Function
                                                      : SymKind::Method;
                break;
            }
            SymbolRec s = base_symbol(fn, kind, loc, file);
            s.name = cg::clang::spelling(fn);
            s.sig_hash = sig_hash_of(cg::clang::arg_type_skeletons(fn));
            s.const_method = cg::clang::is_const_method(fn);
            return s;
        }

        inline auto WalkerBase::function_unique_key(
            const CXCursor&    fn,
            const std::string& file) -> std::string
        {
            return make_unique_key(
                base_function_symbol(fn, cg::clang::location(fn), file));
        }

        inline auto WalkerBase::instance_display_of(
            const CXCursor&  inst,
            std::string_view inst_usr) -> std::string
        {
            if (const auto hit = inst_display_of_.find(inst_usr);
                hit != inst_display_of_.end())
            {
                return hit->second;
            }
            std::vector<std::string> parts;
            CXCursor                 p = cg::clang::semantic_parent(inst);
            while (!cg::clang::is_null(p))
            {
                const CXCursorKind pk = cg::clang::kind(p);
                if (pk == CXCursor_Namespace)
                {
                    const std::string ns = cg::clang::spelling(p);
                    if (!ns.empty())
                    {
                        parts.push_back(ns);
                    }
                }
                else if (cg::clang::is_scope_kind(pk))
                {
                    parts.push_back(cg::clang::instance_spelling(p));
                }
                else
                {
                    break;
                }
                p = cg::clang::semantic_parent(p);
            }
            std::ranges::reverse(parts);
            parts.push_back(cg::clang::instance_spelling(inst));
            std::string display = cg::util::join(parts, "::");
            inst_display_of_.emplace(inst_usr, display);
            return display;
        }

    } // namespace detail

} // namespace cg::extract
