/**
 * @module cg.extract.visitor.emit
 *
 * @brief 走查器继承链的发射层：按游标种类发射记录与边、不下潜子树的函数（头
 *        缓存的子树跳过与分区回放、字段与枚举常量、别名、基说明符、友元、
 *        调用边、包含与导入）。类 WalkerEmit 继承 WalkerBase。
 */
export module cg.extract.visitor.emit;

import std;
import cg.util;
import cg.clang;
import cg.extract.model;
import cg.extract.visitor.common;
import cg.extract.visitor.base;

export namespace cg::extract
{

    namespace detail
    {

        using ::CXCursor;
        using ::CXCursorKind;

        struct WalkerEmit : public WalkerBase
        {
            using WalkerBase::WalkerBase;

            /** @internal 分区回放：缓存产物按记录序原样并入本 TU 抽取。 */
            void replay_partition(const HeadPartition& p)
            {
                for (std::size_t i = 0; i < p.symbols.size(); ++i)
                {
                    if (keys_seen.insert(p.symbols[i].unique_key).second)
                    {
                        out.symbols.push_back(p.symbols[i]);
                        out.symbol_regions.push_back(
                            i < p.symbol_regions.size() ? p.symbol_regions[i]
                                                        : p.file);
                    }
                }
                for (const EdgeRec& e : p.edges)
                {
                    out.edges.push_back(e);
                }
                for (const IncludeRec& i : p.includes)
                {
                    out.includes.push_back(i);
                }
                out.external_dropped += p.external_dropped;
                out.operator_dropped += p.operator_dropped;
                auto& d = out.dropped_by_file[p.file];
                d.first += p.external_dropped;
                d.second += p.operator_dropped;
            }

            /**
             * @brief 头缓存子树跳过判定：命中已回放文件返回 true。
             *
             * 首遇的非主文件先查头缓存——命中即回放分区并入 visited_files，
             * 未命中仅登记 visited_files（记录面需要零产出文件的名字）。
             */
            bool skip_cached_file(const CXCursor& c);

            void field_of(const CXCursor& c, const Ctx& /*ctx*/)
            {
                const cg::clang::SourceLocation loc = cg::clang::location(c);
                const std::string               file = norm(loc);
                if (!under_roots(file, opt))
                {
                    return;
                }
                SymbolRec s = base_symbol(c, SymKind::Field, loc, file);
                s.name = cg::clang::spelling(c);
                const std::string key = push_symbol(std::move(s));
                uses_edges_of(c, key, edge_attrs::uses_site_field);
            }

            void enum_constant_of(const CXCursor& c, const Ctx& /*ctx*/)
            {
                const cg::clang::SourceLocation loc = cg::clang::location(c);
                const std::string               file = norm(loc);
                if (!under_roots(file, opt))
                {
                    return;
                }
                SymbolRec s = base_symbol(c, SymKind::EnumConstant, loc, file);
                s.name = cg::clang::spelling(c);
                push_symbol(std::move(s));
            }

            /**
             * @brief 别名游标 -> SymbolRec + type_alias 边。
             *
             * @internal
             * 目标稍后按裸名解析（通常是另一个记录；底层类型拼写是非限定的）。
             * 指向非项目类型（内建、std::）的别名永远无法解析：在此丢弃，让
             * 未解析边指标反映真正缺失的项目目标、而非设计使然的外部目标。
             */
            void alias_of(const CXCursor& c, const Ctx& /*ctx*/);

            /**
             * @brief 基说明符游标 -> extends 边。
             *
             * @internal
             * 特化基类（referenced 即特化 decl，探针实证 display/USR
             * 带实参）
             * 不再折叠回主模板：实例符号从使用点登记（隐式实例化不进顶层遍
             * 历，显式特化另有声明处登记，push_symbol 按 key 去重），extends
             * 直指实例——CRTP 家族的 overrides/派发消费由此接通。两条例外保
             * 留旧语义：roots 判定走归约链（特化定义或主模板定义任一在根内
             * 即收边，两边都界外仍丢）；依赖形态基类（模板形参作实参）无从
             * 对齐具体实例，指主模板本尊 + is_template_base 标注（可溯源不误
             * 指实例）。
             */
            void base_spec_of(const CXCursor& c, const Ctx& ctx);

            /** @brief 基说明符的访问级别与虚继承位（两条路径共用）。 */
            void apply_base_attrs(const CXCursor& c, EdgeRec& e)
            {
                switch (cg::clang::access_of(c))
                {
                case cg::clang::Access::Protected:
                    e.attrs |= edge_attrs::access_protected;
                    break;
                case cg::clang::Access::Private:
                    e.attrs |= edge_attrs::access_private;
                    break;
                default:
                    break;
                }
                if (cg::clang::is_virtual_base(c))
                {
                    e.attrs |= edge_attrs::is_virtual_base;
                }
            }

            /**
             * @brief 友元游标 -> friend_of 边。
             *
             * @internal
             * src 必须是节点：仅当友元的定义在本翻译单元可见时发射（延迟 src
             * 的边不在记录集里）。
             */
            void friend_of(const CXCursor& c, const Ctx& ctx);

            /**
             * @brief 调用表达式游标 -> calls 边（含出现次数折叠）。
             *
             * @internal
             * 项目允许清单作用在 callee 自己的声明位置（std 容器、运行时函数
             * 等都活在根之外）。实例化的成员/函数模板映射回其主模式：调用落在
             * 模板自己的符号上（DESIGN 第 6 节）。站点身份：外围函数、callee
             * 身份（名字、重载签名、父级）、文件、行。成员调用以 CALL_EXPR
             * 包裹同一 callee 的 MEMBER_REF_EXPR 出现；两者描述同一次书写调用，
             * 因此重复的识别必须与那对区分开：只有同一行上【不同】列的
             * CALL_EXPR 才是第二次书写调用（"return get() + get();"）。
             */
            void call_of(const CXCursor& c, const Ctx& ctx);

            /** @brief token 是否是标识符形态（字母、下划线或波浪号开头）。 */
            [[nodiscard]]
            static auto is_identifier(std::string_view tok) -> bool
            {
                if (tok.empty())
                {
                    return false;
                }
                const char first = tok[0];
                return (first >= 'a' && first <= 'z')
                       || (first >= 'A' && first <= 'Z') || first == '_'
                       || first == '~';
            }

            /**
             * @brief 从游标的 token 拼写里取名字：last 为假时第一个标识符获胜
             *        （普通引用），为真时最后一个标识符获胜（成员表达式）。
             */
            static auto token_name(const CXCursor& ref, bool last)
                -> std::string
            {
                std::string found;
                for (const std::string& tok : cg::clang::token_spellings(ref))
                {
                    if (is_identifier(tok))
                    {
                        found = tok;
                        if (!last)
                        {
                            break; // 第一个标识符获胜
                        }
                    }
                }
                return found; // `last` 时最后一个标识符获胜
            }

            /**
             * @brief clang 无法解析 callee 的调用——模板模式体内的类型依赖
             *        调用（对模板类型的 value 做 "return unwrap(value);"）。
             *
             * @internal
             * libclang 的 referenced() 在那里为 null；调用自身的拼写仍点名
             * callee，由解析器的层级（最可能是裸名）判定是否有项目符号匹配。
             * 名字推导的主规则：callee 是调用第一个 "(" 之前的最后一个标识符，
             * 向前跳过一整组 "`<...>`" 模板实参（"drift`<double>`(...)" 取
             * "drift" 而非 "double"）。这覆盖 libclang 不暴露的 callee 表达式
             * （接收者是唯一直接子游标的依赖成员调用：否则 "self.decay()"
             * 会命名成 "self"）。回退规则：第一个引用形态的直接子游标（clang
             * 把 callee 表达式放在实参之前）。成员表达式先携带接收者
             * （"self.blend"——成员是最后一个标识符 token）；普通引用只携带
             * 名字（"unwrap"——第一个 token）。更晚的子游标是实参：绝不让他们
             * 命名 callee。模板内的转型表达式以 CALL_EXPR 形态出现、token 推导
             * 的名字是转型关键字（"static_cast`<T>`(x)"——参考语料实测 1 万+）。
             * 它们不是 callee。
             */
            void dependent_call_of(const CXCursor& c, const Ctx& ctx);

            /**
             * @brief include 指令游标 -> IncludeRec。
             *
             * @internal
             * token 扫描（INCLUSION_DIRECTIVE 元数据在部分 libclang 构建上不可
             * 靠）：拼接 include 关键字之后的每个 token；"`<...>`"
             * 为尖括号形式，
             * "\"...\"" 为引号形式。
             */
            void include_of(const CXCursor& c);

            /**
             * @brief 命名模块翻译单元的一条 `import `<name>`;` 指令。
             *
             * @internal
             * 该光标仅在 import 对已喂入的 BMI 解析成功时存在（两层
             * 扫描契约；解析退化的翻译单元的模块需求由第一层源文本扫描提供），
             * 其拼写按原文携带被导入名（"std"、"cg.util"、"cg.util.json"；
             * 外部语料可能仍拼出分区导入，按原文记录）。按两层扫描契约做
             * main 文件过滤：只有翻译单元自身书写的 import 成为关系，BMI
             * 再导出的一切不算。
             */
            void import_of(const CXCursor& c)
            {
                const cg::clang::SourceLocation loc = cg::clang::location(c);
                const std::string               file = norm(loc);
                if (file != out.main_file)
                {
                    return; // 非本翻译单元 main 文件所书写
                }
                std::string name = cg::clang::spelling(c);
                if (name.empty())
                {
                    name = cg::clang::display_name(c);
                }
                if (name.empty())
                {
                    return;
                }
                ImportRec rec;
                rec.file = file;
                rec.module_name = std::move(name);
                rec.line = static_cast<int>(loc.line);
                out.imports.push_back(std::move(rec));
            }
        };

        bool WalkerEmit::skip_cached_file(const CXCursor& c)
        {
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               raw{loc.file};
            const auto [it, fresh] = file_skip_.try_emplace(raw);
            if (fresh)
            {
                it->second.normed = raw.empty() ? std::string{} : norm(loc);
                if (raw.empty() || it->second.normed == out.main_file
                    || bridge_ == nullptr)
                {
                    it->second.state = 2;
                }
                else
                {
                    const HeadPartition* hit =
                        bridge_->lookup(it->second.normed);
                    if (hit != nullptr)
                    {
                        out.visited_files.push_back(it->second.normed);
                        replay_partition(*hit);
                        it->second.state = 1;
                    }
                    else
                    {
                        out.visited_files.push_back(it->second.normed);
                        it->second.state = 2;
                    }
                }
            }
            cur_region_ = it->second.normed;
            return it->second.state == 1;
        }

        void WalkerEmit::alias_of(const CXCursor& c, const Ctx& /*ctx*/)
        {
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt))
            {
                return;
            }
            SymbolRec s = base_symbol(c, SymKind::TypeAlias, loc, file);
            s.name = cg::clang::spelling(c);
            const std::string key = push_symbol(std::move(s));

            if (key.empty())
            {
                return;
            }
            std::string target =
                cg::util::trim(cg::clang::underlying_type_spelling(c));
            if (target.empty())
            {
                return;
            }
            if (is_external_alias_target(target))
            {
                note_drop(file, false);
                return;
            }
            EdgeRec e;
            e.src_key = key;
            e.dst.meta.name = std::move(target);
            e.dst.meta.kind = SymKind::Record;
            e.kind = EdgeKind::TypeAlias;
            e.site_file = file;
            e.site_line = static_cast<int>(loc.line);
            out.edges.push_back(std::move(e));
        }

        void WalkerEmit::base_spec_of(const CXCursor& c, const Ctx& ctx)
        {
            if (ctx.parent_key.empty())
            {
                return;
            }
            const CXCursor base = cg::clang::referenced(c);
            if (cg::clang::is_null(base))
            {
                return;
            }
            CXCursor def = cg::clang::definition_of(base);
            if (cg::clang::is_null(def))
            {
                def = base;
            }
            if (!cg::clang::is_record_kind(cg::clang::kind(def)))
            {
                return;
            }
            CXCursor prim = cg::clang::specialized_template(def);
            if (!cg::clang::is_null(prim))
            {
                const CXCursor pdef = cg::clang::definition_of(prim);
                if (!cg::clang::is_null(pdef)
                    && cg::clang::is_record_kind(cg::clang::kind(pdef)))
                {
                    prim = pdef;
                }
            }
            // roots 判定保留归约链：特化定义或主模板定义任一在根内即收。
            const std::string bfile = norm(cg::clang::location(def));
            bool              under = under_roots(bfile, opt);
            if (!under && !cg::clang::is_null(prim))
            {
                under = under_roots(norm(cg::clang::location(prim)), opt);
            }
            if (!under)
            {
                note_drop(cg::clang::location(c), false);
                return;
            }
            // 依赖形态：基说明符的 referenced 是主模板本尊（ClassTemplate，
            // 探针定论——模板形参作实参时拿不到特化 decl）-> 指本尊 + 标注。
            // 本尊就是 def 本身（prim 为 null：specialized_template(本尊)
            // 无值），直用 def，勿经 prim。建议级接线：kind
            // 判据之外， 实参含 dependent（如 Base`<T>`::type 的 typedef
            // 基）同样无实例可 指，走同一路径（原 kind-only
            // 判据漏此形态——helper 从死码转正）。
            if (cg::clang::kind(def) == CXCursor_ClassTemplate
                || (!cg::clang::is_null(prim)
                    && has_dependent_template_argument(def)))
            {
                // 依赖形态一律指本尊：def 本身是本尊（ClassTemplate）时直用
                // def；def 是实参含 dependent 的特化 decl 时指 prim。
                const CXCursor& target =
                    cg::clang::kind(def) == CXCursor_ClassTemplate ? def : prim;
                const std::string tfile = norm(cg::clang::location(target));
                const cg::clang::SourceLocation site = cg::clang::location(c);
                EdgeRec                         e;
                e.src_key = ctx.parent_key;
                e.dst.key = make_record_key(
                    scope_of(target),
                    display_name_of(target),
                    tfile);
                e.dst.is_key = true;
                e.kind = EdgeKind::Extends;
                e.site_file = norm(site);
                e.site_line = static_cast<int>(site.line);
                e.attrs |= edge_attrs::is_template_base;
                apply_base_attrs(c, e);
                out.edges.push_back(std::move(e));
                return;
            }
            // 实例基类：登记实例符号（与显式偏特化声明处登记的 key 同形
            // 态天然去重；隐式实例化只在此登记），边直指实例；顺带补发
            // Specializes→本尊（建议级补齐：隐式实例路径此前不发，与
            // 顶层显式形态不一致）。
            const cg::clang::SourceLocation site = cg::clang::location(c);
            std::string                     bkey;
            if (!cg::clang::is_null(prim))
            {
                const cg::clang::SourceLocation bloc = cg::clang::location(def);
                SymbolRec bs = base_symbol(def, SymKind::Record, bloc, bfile);
                bs.name = display_name_of(def);
                bs.flags = sym_flags::is_template;
                bkey = push_symbol(std::move(bs));
                const std::string pfile = norm(cg::clang::location(prim));
                if (under_roots(pfile, opt))
                {
                    EdgeRec sp;
                    sp.src_key = bkey;
                    sp.dst.key = make_record_key(
                        scope_of(prim),
                        display_name_of(prim),
                        pfile);
                    sp.dst.is_key = true;
                    sp.kind = EdgeKind::Specializes;
                    sp.site_file = norm(site);
                    sp.site_line = static_cast<int>(site.line);
                    out.edges.push_back(std::move(sp));
                }
            }
            else
            {
                bkey =
                    make_record_key(scope_of(def), display_name_of(def), bfile);
            }
            EdgeRec e;
            e.src_key = ctx.parent_key;
            e.dst.key = std::move(bkey);
            e.dst.is_key = true;
            e.kind = EdgeKind::Extends;
            e.site_file = norm(site);
            e.site_line = static_cast<int>(site.line);
            apply_base_attrs(c, e);
            out.edges.push_back(std::move(e));
        }

        void WalkerEmit::friend_of(const CXCursor& c, const Ctx& ctx)
        {
            if (ctx.parent_key.empty())
            {
                return;
            }
            const CXCursor friend_ent = cg::clang::referenced(c);
            if (cg::clang::is_null(friend_ent))
            {
                return;
            }
            CXCursor def = cg::clang::definition_of(friend_ent);
            if (cg::clang::is_null(def))
            {
                return;
            }
            const std::string ffile = norm(cg::clang::location(def));
            if (!under_roots(ffile, opt))
            {
                return;
            }
            const cg::clang::SourceLocation site = cg::clang::location(c);
            if (!under_roots(norm(site), opt))
            {
                return;
            }
            SymbolRec probe = base_symbol(
                def,
                cg::clang::is_record_kind(cg::clang::kind(def))
                    ? SymKind::Record
                    : SymKind::Function,
                cg::clang::location(def),
                ffile);
            probe.name = cg::clang::spelling(def);
            // 位置不进 key 的语义在此显式固定（1:1）：探针只求键，
            // 不承载定位。
            probe.line = 1;
            probe.col = 1;
            probe.sig_hash = sig_hash_of(cg::clang::arg_type_skeletons(def));
            probe.const_method = cg::clang::is_const_method(def);
            EdgeRec e;
            e.src_key = make_unique_key(probe);
            e.dst.key = ctx.parent_key;
            e.dst.is_key = true;
            e.kind = EdgeKind::FriendOf;
            e.site_file = norm(site);
            e.site_line = static_cast<int>(site.line);
            out.edges.push_back(std::move(e));
        }

        void WalkerEmit::call_of(const CXCursor& c, const Ctx& ctx)
        {
            CXCursor ref = cg::clang::referenced(c);
            if (cg::clang::is_null(ref))
            {
                dependent_call_of(c, ctx);
                return;
            }
            const CXCursorKind ref_kind = cg::clang::kind(ref);
            if (ref_kind != CXCursor_CXXMethod
                && ref_kind != CXCursor_FunctionDecl
                && ref_kind != CXCursor_FunctionTemplate)
            {
                return; // 字段、构造函数、值：不是调用边
            }

            const std::string name = cg::clang::spelling(ref);
            if (name.starts_with("operator"))
            {
                note_drop(cg::clang::location(c), true);
                return;
            }
            for (const std::string_view prefix : {"_M_", "__", "_X"})
            {
                if (name.starts_with(prefix))
                {
                    note_drop(cg::clang::location(c), true);
                    return;
                }
            }

            if (!under_roots(norm(cg::clang::location(ref)), opt))
            {
                note_drop(cg::clang::location(c), false);
                return;
            }

            const CXCursor primary = cg::clang::specialized_template(ref);
            if (!cg::clang::is_null(primary))
            {
                ref = primary;
            }

            if (ctx.fn_key.empty())
            {
                return; // 无外围函数（初始化器、NSDMI 等）
            }

            const cg::clang::SourceLocation site = cg::clang::location(c);
            const std::string site_file = norm(site); // 下方用到两次
            CalleeMeta        meta = callee_meta(ref);
            // 重载归属：任一实参 canonical 含 type-parameter（依赖）时
            // 置 arg_dep——同名"非模板+模板"并存时解析侧选模板版。
            {
                std::vector<CXCursor> arg_kids;
                cg::clang::children(
                    c,
                    [&](const CXCursor& ch)
                    {
                        arg_kids.push_back(ch);
                        return false;
                    });
                // 首子是被调用表达式，实参从下标 1 起（fill_arg_records
                // 的 i=1 起步口径）。
                for (std::size_t ai = 1; ai < arg_kids.size(); ++ai)
                {
                    const std::string cs =
                        cg::clang::canonical_type_spelling(arg_kids[ai]);
                    if (cs.find("type-parameter-") != std::string::npos)
                    {
                        meta.arg_dep = true;
                        break;
                    }
                }
            }
            const std::string site_key = std::format(
                "{}|{}|{}|{}|{}|{}",
                ctx.fn_key,
                meta.name,
                meta.sig_hash.value_or(0),
                meta.parent,
                site_file,
                site.line);
            const auto [it, fresh] = call_sites.emplace(site_key, SiteSight{});
            if (fresh)
            {
                it->second.col = site.column;
                EdgeRec e;
                e.src_key = ctx.fn_key;
                e.dst.meta = meta;
                e.kind = EdgeKind::Calls;
                e.site_file = site_file;
                e.site_line = static_cast<int>(site.line);
                if (cg::clang::kind(ref) == CXCursor_CXXMethod)
                {
                    e.attrs |= edge_attrs::dispatch_member;
                    if (cg::clang::is_virtual_method(ref))
                    {
                        e.attrs |= edge_attrs::dispatch_virtual;
                    }
                }
                out.edges.push_back(std::move(e));
                it->second.edge = out.edges.size() - 1;
                return;
            }
            if (cg::clang::kind(c) == CXCursor_CallExpr
                && site.column != it->second.col)
            {
                ++out.edges[it->second.edge].occurrences;
            }
        }

        void WalkerEmit::dependent_call_of(const CXCursor& c, const Ctx& ctx)
        {
            if (ctx.fn_key.empty())
            {
                return;
            }
            const cg::clang::SourceLocation site = cg::clang::location(c);
            const std::string site_file = norm(site); // 下方用到两次
            if (!under_roots(site_file, opt))
            {
                return;
            }
            std::string name = cg::clang::spelling(c);
            if (name.empty())
            {
                const std::vector<std::string> toks =
                    cg::clang::token_spellings(c);
                std::size_t paren = toks.size();
                for (std::size_t i = 0; i < toks.size(); ++i)
                {
                    if (toks[i] == "(")
                    {
                        paren = i;
                        break;
                    }
                }
                if (paren > 0)
                {
                    std::ptrdiff_t i = static_cast<std::ptrdiff_t>(paren) - 1;
                    bool           ok = true;
                    if (i >= 0 && toks[i] == ">")
                    {
                        int depth = 0;
                        while (i >= 0)
                        {
                            if (toks[i] == ">")
                            {
                                ++depth;
                            }
                            else if (toks[i] == "<")
                            {
                                --depth;
                                if (depth == 0)
                                {
                                    break;
                                }
                            }
                            --i;
                        }
                        if (i < 0 || depth != 0)
                        {
                            ok = false; // 不配对：不是模板实参
                        }
                        else
                        {
                            --i;
                        }
                    }
                    if (ok && i >= 0 && is_identifier(toks[i]))
                    {
                        name = toks[i];
                    }
                }
            }
            if (name.empty())
            {
                cg::clang::children(
                    c,
                    [&](const CXCursor& ch)
                    {
                        if (!name.empty())
                        {
                            return false;
                        }
                        const CXCursorKind ck = cg::clang::kind(ch);
                        const bool member_like = ck == CXCursor_MemberRefExpr
                                                 || ck == CXCursor_TemplateRef;
                        const bool value_like = ck == CXCursor_OverloadedDeclRef
                                                || ck == CXCursor_DeclRefExpr;
                        if (!member_like && !value_like)
                        {
                            return false;
                        }
                        std::string candidate = cg::clang::spelling(ch);
                        if (candidate.empty())
                        {
                            candidate = cg::clang::display_name(ch);
                        }
                        if (candidate.empty())
                        {
                            candidate = token_name(ch, member_like);
                        }
                        if (!candidate.empty())
                        {
                            name = std::move(candidate);
                        }
                        return false; // 仅直接子游标
                    });
            }
            if (name.empty())
            {
                return;
            }
            const char first = name[0];
            const bool identifier_like = (first >= 'a' && first <= 'z')
                                         || (first >= 'A' && first <= 'Z')
                                         || first == '_' || first == '~';
            if (!identifier_like)
            {
                return; // 编译器合成的拼写是噪声
            }
            if (name.starts_with("operator"))
            {
                note_drop(site_file, true);
                return;
            }
            if (name == "static_cast" || name == "dynamic_cast"
                || name == "const_cast" || name == "reinterpret_cast")
            {
                return;
            }
            const std::string site_key = std::format(
                "{}|{}|{}|{}",
                ctx.fn_key,
                name,
                site_file,
                site.line);
            if (!dependent_sites_seen.insert(site_key).second)
            {
                return;
            }
            EdgeRec e;
            e.src_key = ctx.fn_key;
            e.dst.meta.name = name;
            e.dst.meta.kind = SymKind::Function;
            // 重载归属：模板上下文的依赖调用，实参几乎必为依赖类型
            // （本函数的进入条件即 referenced 为 null 的模板体调用）——
            // arg_dep 置位后，解析侧在同名"非模板+模板"并存时选模板版。
            {
                std::vector<CXCursor> arg_kids;
                cg::clang::children(
                    c,
                    [&](const CXCursor& ch)
                    {
                        arg_kids.push_back(ch);
                        return false;
                    });
                for (std::size_t ai = 1; ai < arg_kids.size(); ++ai)
                {
                    const std::string cs =
                        cg::clang::canonical_type_spelling(arg_kids[ai]);
                    if (cs.find("type-parameter-") != std::string::npos)
                    {
                        e.dst.meta.arg_dep = true;
                        break;
                    }
                }
            }
            e.kind = EdgeKind::Calls;
            e.site_file = site_file;
            e.site_line = static_cast<int>(site.line);
            out.edges.push_back(std::move(e));
        }

        void WalkerEmit::include_of(const CXCursor& c)
        {
            const cg::clang::SourceLocation loc = cg::clang::location(c);
            const std::string               file = norm(loc);
            if (!under_roots(file, opt))
            {
                return;
            }

            std::string text;
            bool        past_keyword = false;
            for (const std::string& tok : cg::clang::token_spellings(c))
            {
                if (!past_keyword)
                {
                    if (tok == "include" || tok == "include_next"
                        || tok == "import")
                    {
                        past_keyword = true;
                    }
                    continue;
                }
                text += tok;
            }
            IncludeRec rec;
            rec.file = file;
            rec.line = static_cast<int>(loc.line);
            if (text.starts_with('<'))
            {
                rec.angled = true;
                rec.target = text.substr(1);
                if (rec.target.ends_with('>'))
                {
                    rec.target.pop_back();
                }
            }
            else if (text.starts_with('"'))
            {
                rec.target = text.substr(1);
                if (rec.target.ends_with('"'))
                {
                    rec.target.pop_back();
                }
            }
            else
            {
                rec.target = std::move(text);
            }
            if (!rec.target.empty())
            {
                out.includes.push_back(std::move(rec));
            }
        }

    } // namespace detail

} // namespace cg::extract
