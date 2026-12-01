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
import cg.clang;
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

            cg::util::StringMap<std::string> path_cache_;

            explicit WalkerBase(
                const ExtractOptions&    o,
                cg::util::PathCaseCache& cases)
                : opt(o), case_cache(cases)
            {
            }

            /**
             * @internal 卫生计数器的头缓存按文件拆账（缓存关闭时只走聚合
             * 计数，零额外开销）：external=false 记 external_dropped。
             */
            void note_drop(const cg::clang::SourceLocation& loc, bool oper);

            void note_drop(const std::string& file, bool oper);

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
             * @brief 在项目允许清单与主模板折叠策略下，把一个记录声明游标
             *        （来自声明类型走查）解析为 USES 边终点。
             *
             * @internal
             * 与 extends 相同的存储立场：根内已定义主模板的特化（隐式或显式）
             * 落到主模板的节点，因为那是符号侧铸造的唯一节点。外部记录（std、
             * 系统头）完全不产边——std 类型是文档化的 USES 非目标（其定义在
             * 索引根之外）；作为外部模板实参嵌套的项目类型仍会浮出，因为类型
             * 走查会递归进实参。定义在本翻译单元不可见的项目前向声明延迟到
             * 名字解析（定义活在另一个翻译单元的解析里）。特化：折叠到主
             * 模板，绝不信任特化游标自己的位置（隐式实例化携带使用点位置，
             * 会键落空）。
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

        inline std::string WalkerBase::norm(
            const cg::clang::SourceLocation& loc)
        {
            const std::string raw{loc.file};
            if (const auto hit = path_cache_.find(raw);
                hit != path_cache_.end())
            {
                return hit->second;
            }
            std::string normed = normalized(loc, opt, case_cache);
            path_cache_.emplace(raw, normed);
            return normed;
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

        inline bool WalkerBase::uses_dst_of(const CXCursor& decl, EdgeDst& dst)
        {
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
                dst.key = make_record_key(
                    scope_of(def),
                    display_name_of(def),
                    norm(cg::clang::location(def)));
                dst.is_key = true;
                return true;
            }
            if (cg::clang::is_record_kind(cg::clang::kind(decl))
                && under_roots(norm(cg::clang::location(decl)), opt))
            {
                dst.meta = CalleeMeta{};
                dst.meta.name = display_name_of(decl);
                dst.meta.ns = ns_path_of(decl);
                dst.meta.parent = parent_record_name(decl);
                dst.meta.kind = SymKind::Record;
                dst.is_key = false;
                return true; // 项目前向声明：按名延迟
            }
            return false; // 外部类型（std/系统）：不产 USES 边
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

    } // namespace detail

} // namespace cg::extract
