/**
 * @module cg.extract.visitor.emit
 *
 * @brief 走查器继承链的发射层：按游标种类发射记录与边、不下潜子树的函数（头
 *        缓存的子树跳过与分区回放、字段与枚举常量、别名、基说明符、友元、
 *        调用边、包含与导入）。类 WalkerEmit 继承 WalkerBase。
 */
export module cg.extract.visitor.emit;

import std;
import cg.clang.capi.model;
import cg.clang.capi.cursor;
import cg.clang.capi.type;
import cg.clang.capi.instwalk;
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
                for (const UnresolvedCallRec& u : p.unresolved_calls)
                {
                    static_cast<void>(register_dependent_site(
                        u.src_key,
                        u.callee_text,
                        u.site_file,
                        u.site_line,
                        u.site_col,
                        u.reason));
                    out.unresolved_calls.push_back(u);
                }
                for (const IncludeRec& i : p.includes)
                {
                    out.includes.push_back(i);
                }
                for (const InstCallEvidence& ev : p.inst_evidence)
                {
                    out.inst_evidence.push_back(ev);
                    out.inst_evidence_regions.push_back(p.file);
                }
                // 回放分区里的实例函数体不再走查，只登记见过；它们不占预算，
                // 主文件里新发现的实例不会因为头文件里回放的实例而被截断。
                for (const InstSeenRec& seen : p.inst_seen)
                {
                    if (!replayed_inst_usrs_.insert(seen.inst_usr).second)
                    {
                        continue;
                    }
                    ++out.inst_bodies_seen;
                    if (seen.truncated)
                    {
                        ++out.inst_bodies_truncated;
                    }
                    out.inst_seen.push_back(seen);
                    out.inst_seen_regions.push_back(p.file);
                }
                for (const InstCallSiteRec& cs : p.inst_call_sites)
                {
                    out.inst_call_sites.push_back(cs);
                    out.inst_call_sites_regions.push_back(p.file);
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
             * 目标按声明取身份，与使用边走同一份目标认定：底层类型所指的
             * 声明看得到定义就写精确键（记录、枚举或另一个别名），只有项目
             * 内的前置声明才按名延迟。取不到声明（内建类型、函数类型、模板
             * 形参）或声明在项目根之外时不发边，计一次目标在项目之外的
             * 丢弃——未解析边计数只反映真正缺失的项目目标。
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

            /**
             * @brief 调用站点的折叠键：外围函数、被调方名字、签名哈希、父
             *        类、站点文件与行。
             *
             * @internal 发出来的调用边与目标在项目根之外而丢弃的调用边共
             *           用它，两条路口径一致：一条边（一个站点行）计一次。
             */
            [[nodiscard]]
            static auto call_site_key(
                const Ctx&         ctx,
                const CalleeMeta&  meta,
                const std::string& site_file,
                int                site_line) -> std::string
            {
                return std::format(
                    "{}|{}|{}|{}|{}|{}",
                    ctx.fn_key,
                    meta.name,
                    meta.sig_hash.value_or(0),
                    meta.parent,
                    site_file,
                    site_line);
            }

            /**
             * @brief 引擎无法解析目标的调用点——模板体与泛型匿名函数里的依赖
             *        调用，或宏展开调用。
             *
             * @internal 直接从文件缓冲读取被调表达式的源码文字（零分词），过滤
             *           非
             * CallExpr（如依赖成员字段访问）、运算符调用与显式转型；
             *           登记依赖站点供模板实例体走查对位，同时发出
             *           UnresolvedCallRec，不再为依赖调用构造按名猜测的
             * EdgeRec。
             */
            void dependent_call_of(const CXCursor& c, const Ctx& ctx);

            /** @brief 归约并过项目根检查后的可调用目标信息。 */
            struct ResolvedCalleeTarget
            {
                CXCursor    effective{};
                CXCursor    primary_def{};
                std::string primary_file;
                bool        is_instance = false;
            };

            /** @brief 游标种类是否属于调用边关注的被调函数或方法声明。 */
            [[nodiscard]]
            static auto is_callable_ref_kind(CXCursorKind k) -> bool
            {
                return k == CXCursor_CXXMethod || k == CXCursor_FunctionDecl
                       || k == CXCursor_FunctionTemplate;
            }

            /**
             * @brief 将被调游标沿特化链折回主模板、取主模板定义并做项目根检查。
             *
             * @param raw_ref 调用表达式引用的原始声明游标。
             * @return 落在项目根内时返回归约后的目标信息；界外返回空。
             */
            [[nodiscard]]
            auto resolve_project_callee_target(const CXCursor& raw_ref)
                -> std::optional<ResolvedCalleeTarget>
            {
                const CXCursor primary =
                    cg::clang::primary_template_of(raw_ref);
                const bool is_instance =
                    !cg::clang::equal_cursors(primary, raw_ref);
                CXCursor pdef = primary;
                if (is_instance)
                {
                    const CXCursor def = cg::clang::definition_of(primary);
                    if (!cg::clang::is_null(def))
                    {
                        pdef = def;
                    }
                }
                const std::string pfile = norm(cg::clang::location(pdef));
                if (!under_roots(pfile, opt))
                {
                    return std::nullopt;
                }
                return ResolvedCalleeTarget{
                    .effective = is_instance ? primary : raw_ref,
                    .primary_def = pdef,
                    .primary_file = pfile,
                    .is_instance = is_instance};
            }

            /** @brief 记录一条调用者调用项目模板实例的使用点。 */
            void record_template_instance_call(
                std::string_view caller_key,
                std::string_view primary_key,
                std::string_view inst_display,
                std::string_view inst_usr,
                std::string_view site_file,
                int              site_line,
                int              site_col,
                std::string_view origin_region);

            /**
             * @brief 处理共享走查器在实例函数体内发现的单条调用表达式：记录下层
             *        实例调用点，并把对得上主模板依赖站点的调用直接产出为证据。
             */
            void record_instance_body_call(
                const cg::clang::WalkedInstance&   inst,
                std::string_view                   primary_key,
                std::string_view                   inst_display,
                std::string_view                   origin_region,
                const cg::clang::InstanceBodyCall& body_call);

            /**
             * @brief 主走查结束后调用共享模板实例走查器，严格两阶段广度优先走查
             *        本翻译单元内全部项目模板实例体并产出证据与见到实例记录。
             *
             * @param tu_root 翻译单元根游标。
             */
            void walk_template_instances(const CXCursor& tu_root);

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
            const std::string key =
                push_symbol(base_type_symbol(c, SymKind::TypeAlias, loc, file));

            if (key.empty())
            {
                return;
            }
            const CXCursor target = cg::clang::alias_target_declaration(c);
            // 目标是别名或枚举、在项目之内、又是从模板的成员实例化出来的
            // （类模板实例的成员）：走查器只登记模板里写出来的那一份，库
            // 里没有这个目标的节点，不发边；目标在项目之内，不计目标在项
            // 目之外的丢弃。模板本身在项目之外的（标准库容器的成员别名）
            // 不走这里，照下面的目标认定计一次目标在项目之外。记录目标也
            // 不走这里：记录的目标认定自带折回模板的那一份。
            if (cg::clang::is_alias_or_enum_kind(cg::clang::kind(target))
                && under_roots(norm(cg::clang::location(target)), opt)
                && cg::clang::is_instantiated_member(target))
            {
                return;
            }
            EdgeDst dst;
            if (cg::clang::is_null(target) || !uses_dst_of(target, dst))
            {
                note_drop(file, false);
                return;
            }
            // 目标就是别名自己这个符号：同一作用域里重复声明的同名别名，
            // 后一个声明的目标是前一个，两者入库后是同一个节点。别名指向
            // 自己没有信息，不发边；目标在项目之内，不计目标在项目之外的
            // 丢弃。
            if (dst.is_key && dst.key == key)
            {
                return;
            }
            EdgeRec e;
            e.src_key = key;
            e.dst = dst;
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
            if (!is_callable_ref_kind(ref_kind))
            {
                return; // 字段、构造函数、值：不是调用边
            }

            const std::string name = cg::clang::spelling(ref);
            if (cg::clang::is_ignored_callee_name(name))
            {
                note_drop(cg::clang::location(c), true);
                return;
            }

            const CXCursor raw_ref = ref;
            const auto     target = resolve_project_callee_target(raw_ref);
            if (!target.has_value())
            {
                // 目标在项目根之外，这条调用边不发：有外围函数时按站点行
                // 计一次丢弃，与发出来的调用边同一口径；没有外围函数的调
                // 用（初始化器、类内默认成员初始化等）本来就不成边，不计。
                if (!ctx.fn_key.empty())
                {
                    const cg::clang::SourceLocation site =
                        cg::clang::location(c);
                    const std::string site_file = norm(site);
                    if (dropped_call_sites
                            .insert(call_site_key(
                                ctx,
                                callee_meta(raw_ref),
                                site_file,
                                static_cast<int>(site.line)))
                            .second)
                    {
                        note_drop(site_file, false);
                    }
                }
                return;
            }

            if (target->is_instance)
            {
                ref = target->effective;
            }

            if (ctx.fn_key.empty())
            {
                return; // 无外围函数（初始化器、NSDMI 等）
            }

            const cg::clang::SourceLocation site = cg::clang::location(c);
            const std::string site_file = norm(site); // 下方用到三次
            if (target->is_instance && cg::clang::kind(c) == CXCursor_CallExpr)
            {
                // 只记录带函数体定义的实例调用点，保证 template_inst_calls 与
                // template_seen_instances 同口径，不落无定义幽灵实例。
                if (const auto inst = cg::clang::template_instance_of(c))
                {
                    record_template_instance_call(
                        ctx.fn_key,
                        function_unique_key(
                            target->primary_def,
                            target->primary_file),
                        instance_display_of(inst->decl, inst->inst_usr),
                        inst->inst_usr,
                        site_file,
                        static_cast<int>(site.line),
                        static_cast<int>(site.column),
                        cur_region_);
                }
            }
            const CalleeMeta  meta = callee_meta(ref);
            const std::string site_key = call_site_key(
                ctx,
                meta,
                site_file,
                static_cast<int>(site.line));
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
                e.site_col = static_cast<int>(site.column);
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
            if (cg::clang::kind(c) != CXCursor_CallExpr || ctx.fn_key.empty())
            {
                return;
            }
            const cg::clang::SourceLocation site = cg::clang::location(c);
            const std::string site_file = norm(site); // 下方用到两次
            if (!under_roots(site_file, opt))
            {
                return;
            }
            if (cg::clang::is_operator_spelling(cg::clang::spelling(c)))
            {
                note_drop(site_file, true);
                return;
            }
            const std::optional<cg::clang::CalleeExprText> expr =
                cg::clang::callee_expr_text(c);
            if (!expr.has_value() || expr->text.empty())
            {
                return;
            }
            const UnresolvedCallReason reason =
                expr->from_macro
                    ? UnresolvedCallReason::MacroOrUnrecognized
                    : (ctx.in_generic_lambda
                           ? UnresolvedCallReason::GenericLambda
                           : (ctx.in_template
                                  ? UnresolvedCallReason::
                                        DependentUninstantiated
                                  : UnresolvedCallReason::MacroOrUnrecognized));
            const int site_line = static_cast<int>(site.line);
            const int site_col = static_cast<int>(site.column);
            if (!register_dependent_site(
                    ctx.fn_key,
                    expr->text,
                    site_file,
                    site_line,
                    site_col,
                    reason))
            {
                return;
            }
            out.unresolved_calls.push_back(
                UnresolvedCallRec{
                    .src_key = ctx.fn_key,
                    .site_file = site_file,
                    .site_line = site_line,
                    .site_col = site_col,
                    .callee_text = expr->text,
                    .reason = reason});
        }

        void WalkerEmit::record_template_instance_call(
            std::string_view caller_key,
            std::string_view primary_key,
            std::string_view inst_display,
            std::string_view inst_usr,
            std::string_view site_file,
            int              site_line,
            int              site_col,
            std::string_view origin_region)
        {
            out.inst_call_sites.push_back(
                InstCallSiteRec{
                    .caller_key = std::string{caller_key},
                    .primary_key = std::string{primary_key},
                    .site_file = std::string{site_file},
                    .site_line = site_line,
                    .site_col = site_col,
                    .inst_display = std::string{inst_display},
                    .inst_usr = std::string{inst_usr}});
            if (bridge_ != nullptr)
            {
                out.inst_call_sites_regions.emplace_back(origin_region);
            }
        }

        void WalkerEmit::record_instance_body_call(
            const cg::clang::WalkedInstance&   inst,
            std::string_view                   primary_key,
            std::string_view                   inst_display,
            std::string_view                   origin_region,
            const cg::clang::InstanceBodyCall& body_call)
        {
            const CXCursor tgt = cg::clang::referenced(body_call.call);
            if (cg::clang::is_null(tgt))
            {
                return;
            }
            const CXCursorKind tk = cg::clang::kind(tgt);
            if (!is_callable_ref_kind(tk)
                || cg::clang::is_ignored_callee_name(cg::clang::spelling(tgt)))
            {
                return;
            }
            const auto target = resolve_project_callee_target(tgt);
            if (!target.has_value())
            {
                return;
            }
            const cg::clang::SourceLocation site =
                cg::clang::location(body_call.call);
            const std::string site_file = norm(site);
            const int         site_line = static_cast<int>(site.line);
            const int         site_col = static_cast<int>(site.column);
            if (body_call.nested_inst.has_value())
            {
                const auto& nested = *body_call.nested_inst;
                record_template_instance_call(
                    primary_key,
                    function_unique_key(
                        target->primary_def,
                        target->primary_file),
                    instance_display_of(nested.decl, nested.inst_usr),
                    nested.inst_usr,
                    site_file,
                    site_line,
                    site_col,
                    origin_region);
            }
            const auto dep_it = dependent_call_sites_.find(
                dependent_site_id(primary_key, site_file, site_line, site_col));
            if (dep_it == dependent_call_sites_.end())
            {
                return;
            }
            const bool is_virt =
                tk == CXCursor_CXXMethod && cg::clang::is_virtual_method(tgt)
                && !cg::clang::is_qualified_call(body_call.call);
            std::string static_recv_key;
            if (is_virt)
            {
                static_recv_key = record_key_of_decl(
                    cg::clang::virtual_call_receiver_decl(
                        body_call.call,
                        inst.inst_def,
                        tgt));
            }
            out.inst_evidence.push_back(
                InstCallEvidence{
                    .src_key = std::string{primary_key},
                    .site_file = site_file,
                    .site_line = site_line,
                    .site_col = site_col,
                    .dst_meta = callee_meta(target->effective),
                    .is_virtual = is_virt,
                    .inst_display = std::string{inst_display},
                    .inst_usr = inst.inst_usr,
                    .callee_text = dep_it->second.callee_text,
                    .unresolved_reason = dep_it->second.reason,
                    .static_receiver_key = std::move(static_recv_key)});
            if (bridge_ != nullptr)
            {
                out.inst_evidence_regions.emplace_back(origin_region);
            }
        }

        void WalkerEmit::walk_template_instances(const CXCursor& tu_root)
        {
            std::string cur_primary_key;
            std::string cur_inst_display;
            std::string cur_origin_region;
            cg::clang::walk_template_instances(
                tu_root,
                replayed_inst_usrs_,
                [&](std::string_view raw_file) -> bool
                {
                    if (bridge_ != nullptr)
                    {
                        if (const auto hit = file_skip_.find(raw_file);
                            hit != file_skip_.end() && hit->second.state == 1)
                        {
                            return false;
                        }
                    }
                    return under_roots(norm_raw(raw_file), opt);
                },
                [&](const CXCursor& primary_def) -> bool
                {
                    return under_roots(
                        norm(cg::clang::location(primary_def)),
                        opt);
                },
                [&](const cg::clang::WalkedInstance& inst)
                {
                    const std::string primary_file =
                        norm(cg::clang::location(inst.primary_def));
                    cur_primary_key =
                        function_unique_key(inst.primary_def, primary_file);
                    cur_inst_display =
                        instance_display_of(inst.decl, inst.inst_usr);
                    cur_origin_region = bridge_ != nullptr
                                            ? norm_raw(inst.origin_file)
                                            : std::string{};
                    ++out.inst_bodies_seen;
                    out.inst_seen.push_back(
                        InstSeenRec{
                            .primary_key = cur_primary_key,
                            .inst_display = cur_inst_display,
                            .inst_usr = inst.inst_usr,
                            .truncated = inst.truncated});
                    if (bridge_ != nullptr)
                    {
                        out.inst_seen_regions.push_back(cur_origin_region);
                    }
                    if (inst.truncated)
                    {
                        ++out.inst_bodies_truncated;
                    }
                },
                [&](const cg::clang::WalkedInstance&   inst,
                    const cg::clang::InstanceBodyCall& body_call)
                {
                    record_instance_body_call(
                        inst,
                        cur_primary_key,
                        cur_inst_display,
                        cur_origin_region,
                        body_call);
                });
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
