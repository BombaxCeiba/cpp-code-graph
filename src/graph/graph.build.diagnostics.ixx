/**
 * @module cg.graph.build.diagnostics
 *
 * @brief 诊断分类与良性错误：模块接口产物失败分类、方言语义残余分类、
 *        读取错误分类、良性错误家族白名单与判定、失败类与瞬态判定。
 *
 * @internal cg.graph.build 再导出本单元，细节命名空间的
 *           名字对导入方照旧可见。
 */
export module cg.graph.build.diagnostics;

import std;
import cg.util;
import cg.clang.capi.model;
import cg.clang.driver;
import cg.clang.compile_db.model;
import cg.clang.tu.lex;
import cg.clang.tu.imports;
import cg.clang.bmi.build;
import cg.graph.build.digest;

export namespace cg::graph
{
    namespace detail
    {
        /**
         * @brief text 中自 from 起第一个'单引号'区间（诊断以这种方式引用模块
         *        名 / pcm 路径）。
         */
        [[nodiscard]]
        inline auto quoted_span(std::string_view text, std::size_t from)
            -> std::string_view
        {
            const std::size_t open = text.find('\'', from);
            if (open == std::string_view::npos)
            {
                return {};
            }
            const std::size_t close = text.find('\'', open + 1);
            if (close == std::string_view::npos)
            {
                return {};
            }
            return text.substr(open + 1, close - open - 1);
        }

        /**
         * @brief 一个模块 TU 的 BMI 集的喂给前校验（契约的"先校验再喂给"）。
         *
         * 每个喂给的 pcm 必须存在，且库记录的生产者编译器与已加载引擎版本
         * 一致（pcm 格式锁——clang 以静默的 rc=4 拒绝异版本 pcm，故 ccg
         * 拒绝喂给并点名差异轴）。返回分类后的失败文本，喂给安全可解析时
         * 返回 ""。
         *
         * @internal
         * 无喂给的 TU 只有在撰写命名模块导入时才是 BMI 硬失败；头单元降级
         * 与经典重放都能正常解析。失败路径的分类器在解析真正死亡时才点名
         * 类别——快乐路径零开销零误报（路由层已用喂给或预定失败把现实情形
         * 提前拦截）。生产者-引擎版本检查仅对 clang 生产者有意义；
         * 非 clang 的生产者（MSVC 工具链侧）由 msbuild 路由处理。
         */
        [[nodiscard]]
        inline auto validate_bmi_feeds(
            const cg::clang::CompileCommand& cc,
            const std::string&               engine_token) -> std::string
        {
            if (cc.module_feeds.empty())
            {
                return {};
            }
            namespace fs = std::filesystem;
            std::string missing_names;
            std::string missing_pcm;
            std::size_t missing_count = 0;
            for (const cg::clang::ModuleFeed& feed : cc.module_feeds)
            {
                std::error_code ec;
                // 0 字节/半截 pcm 绝不可喂给：它们会让 clang 静默 rc=4，且旧
                // 缓存会永久复用。按缺失处理 → 明年的运行会重建。
                if (fs::is_regular_file(fs::path{feed.pcm}, ec) && !ec
                    && fs::file_size(fs::path{feed.pcm}, ec) > 0 && !ec)
                {
                    continue;
                }
                if (missing_count++ != 0)
                {
                    missing_names += ", ";
                    missing_pcm += ", ";
                }
                missing_names += feed.name;
                missing_pcm += feed.pcm;
            }
            if (missing_count > 0)
            {
                return std::format(
                    "module-bmi-missing: module{}{} ({}) - the recorded BMI "
                    "file(s) are not on disk; rebuild the target "
                    "(or re-run cmake) "
                    "so the compile db's module flags point at existing BMIs",
                    missing_count == 1 ? " " : "s ",
                    missing_names,
                    missing_pcm);
            }
            const std::string producer =
                cg::clang::compiler_version(cc.compiler, cc.directory);
            if (!producer.empty() && !engine_token.empty()
                && producer != engine_token)
            {
                return std::format(
                    "bmi-config-mismatch [axis: pcm producer version (format "
                    "lock)]: the compile db's compiler '{}' reports clang "
                    "version "
                    "'{}' but the loaded parse engine is '{}' - pcms "
                    "cross-version "
                    "are rejected silently (rc=4, no diagnostics), so feeding "
                    "was "
                    "refused; index with an engine matching the producer or "
                    "rebuild "
                    "the tree with the engine's toolchain",
                    cc.compiler,
                    producer,
                    engine_token);
            }
            return {};
        }

        /**
         * @brief 为模块喂给 TU 分类硬 CXError_ASTReadError（rc=4：无
         * TU、无诊断）。
         *
         * 从 ccg 自记键点名差异轴：库逐条目记录的生产者版本，与消费者
         * 的 -std 相对产出被喂 pcm 的接口单元的 -std。每个比较的两侧
         * 都是 ccg 自己从编译数据库加载的事实——clang 只在驱动器模式重放中
         * 才点名该轴。非 BMI 拒绝（无模块喂给）时返回空串，保留原始错误文本。
         */
        [[nodiscard]]
        inline auto classify_ast_read_error(
            const cg::clang::CompileCommand&        cc,
            const std::string&                      engine_token,
            const cg::util::StringMap<std::string>& producer_std_of)
            -> std::string
        {
            if (cc.module_feeds.empty())
            {
                return {};
            }
            const std::string producer =
                cg::clang::compiler_version(cc.compiler, cc.directory);
            if (!producer.empty() && !engine_token.empty()
                && producer != engine_token)
            {
                return std::format(
                    "bmi-config-mismatch [axis: pcm producer version (format "
                    "lock)]: producer '{}' vs loaded engine '{}' - rebuild the "
                    "BMIs with the engine's toolchain or switch the engine",
                    producer,
                    engine_token);
            }
            const std::string consumer_std = std_of_argv(cc.argv);
            if (!consumer_std.empty())
            {
                std::string differing;
                for (const cg::clang::ModuleFeed& feed : cc.module_feeds)
                {
                    const auto it = producer_std_of.find(feed.pcm);
                    if (it == producer_std_of.end() || it->second.empty()
                        || it->second == consumer_std)
                    {
                        continue;
                    }
                    differing += std::format(
                        "[{}: producer -std={}]",
                        feed.name,
                        it->second);
                }
                if (!differing.empty())
                {
                    return std::format(
                        "bmi-config-mismatch [axis: -std]: this TU replays "
                        "-std={} but the interface units that produced "
                        "its BMIs "
                        "were compiled with {} - rebuild the tree with one "
                        "language standard",
                        consumer_std,
                        differing);
                }
            }
            return std::format(
                "bmi-config-mismatch [axes from ccg's own key: engine version "
                "'{}'; producer '{}'; -std='{}'; {} BMI feeds fed]: clang "
                "rejected "
                "a pcm without diagnostics (fingerprinted config axis, "
                "from a pre-measured feasibility matrix); replay the argv "
                "with `{} -fsyntax-only` for "
                "the one-line detail",
                engine_token,
                producer.empty() ? "<unknown>" : producer,
                consumer_std.empty() ? "<none>" : consumer_std,
                cc.module_feeds.size(),
                cc.compiler.empty() ? "clang++" : cc.compiler);
        }

        /**
         * @brief 从首个诊断拼写分类模块 TU 的可恢复错误解析：分类学里高声的
         *        模块失败类（module-not-found、partition-not-fed、
         *        two-stdlib-clash）。
         *
         * 无匹配时返回 ""（保留原始首错）。
         *
         * @internal
         * two-stdlib-clash 的判定：TU 有模块投喂在场（无 pcm 则物理上不
         * 可能两套实体相撞）、错误数达 10 以上（真混合 TU 是几十条起的
         * 重定义风暴，6 是被 FooBiz 六条转换歧义证伪的旧下界）、且
         * 首错含重定义/ODR 歧义特异拼写（reference to '<名>' is
         * ambiguous——conversion/call 的重载解析歧义是方言差异，不含该
         * 前缀）/using 声明目标冲突字样。mix（混用 import std; 的 pcm 与
         * 文本包含的外来标准库头）绝不喂 std.pcm。
         */
        [[nodiscard]]
        inline auto classify_module_diag_failure(
            const std::string&               first,
            std::size_t                      error_count,
            const cg::clang::CompileCommand& cc) -> std::string
        {
            const std::string_view text{first};
            if (text.find("PCM file ") != std::string_view::npos
                && text.find("not found") != std::string_view::npos)
            {
                const std::string_view pcm = quoted_span(text, 0);
                std::string            module;
                for (const cg::clang::ModuleFeed& feed : cc.module_feeds)
                {
                    if (pcm.empty() || feed.pcm == pcm)
                    {
                        module = feed.name;
                        break;
                    }
                }
                return std::format(
                    "module-bmi-missing: module '{}' ({}) - the BMI "
                    "file is not "
                    "loadable; rebuild the target",
                    module.empty() ? std::string{pcm} : module,
                    pcm.empty() ? std::string{"<unknown pcm>"}
                                : std::string{pcm});
            }
            if (const std::size_t at =
                    text.find("failed to find module file for module '");
                at != std::string_view::npos)
            {
                const std::string_view name = quoted_span(text, at);
                return std::format(
                    "partition-not-fed: module '{}' - the partition's pcm "
                    "mapping "
                    "was not fed to this parse (partitions need "
                    "-fmodule-file=mod:part=... at EVERY consuming compile)",
                    name);
            }
            if (const std::size_t at = text.find("module '");
                at != std::string_view::npos
                && text.find("' not found", at) != std::string_view::npos)
            {
                const std::string_view name = quoted_span(text, at);
                return std::format(
                    "module-not-found: no BMI mapping was fed for module '{}' "
                    "(check the compile db's module flags / .modmap)",
                    name);
            }
            if (cg::clang::is_module_attachment_conflict(text))
            {
                // 归属冲突：诊断拼写自带模块名，失败文本不重复点名；
                // 工程侧修法（module; 片段 / purview 内单次包含）由
                // 共享的格式化函数携带。
                return cg::clang::module_attachment_conflict_failure(first, {});
            }
            // 前置门：一个模块投喂都没有的 TU 物理上不可能出现两套
            // 标准库实体相撞（真混合 TU 必然带着 std feed 在场）——
            // 无 feeds 时本分支整体放行，诊断落到方言分类器/原始首错。
            //
            // 阈值现状披露：本下界 10 **高于默认诊断上限**（clang.tu 的
            // diag_cap：未设 CCG_DEBUG_DIAGS 时为 8），error_count 是截断
            // 后的计数，默认运行下永远到不了 10——two-stdlib-clash 分类
            // 在默认配置中不可达。这是有意的取舍而非疏漏：真库索引调优
            // 实测大库该分类无真阳性，而拼写判据（redefinition
            // / reference-to-ambiguous / using 冲突）已把误报拦在阈值之前；
            // 阈值抬高只为挡"六条转换歧义"类假风暴（FooBiz 六条
            // 歧义证伪了旧下界 6）。真阳性要具名时经 -v 看完整首错，或设
            // CCG_DEBUG_DIAGS 解除诊断上限（diag_cap=0）后重跑。
            if (!cc.module_feeds.empty() && error_count >= 10)
            {
                // ambiguous 只认 ODR 特异拼写 reference to '<名>' is
                // ambiguous（两套实体同名打架）；conversion/call 的
                // 重载解析歧义（方言差异）不含 "reference to '" 前缀。
                const bool clash =
                    text.find("redefinition") != std::string_view::npos
                    || (text.find("reference to '") != std::string_view::npos
                        && text.find("is ambiguous") != std::string_view::npos)
                    || text.find(
                           "conflicts with target of using "
                           "declaration")
                           != std::string_view::npos;
                if (clash)
                {
                    return "two-stdlib-clash: the TU mixes `import std;` "
                           "pcms with "
                           "textually included STL headers of a (foreign) "
                           "stdlib - "
                           "never feed std.pcm to such a TU (a measured "
                           "failure mode)";
                }
            }
            return {};
        }

        /**
         * @brief 从首个诊断拼写分类 cl 方言的 permissive 语义失败：MSVC
         *        （默认 permissive）从不语义检查未实例化的模板体，另有
         *        个别宽松特化规则，clang 则在定义处即检查非依赖代码——
         *        四类拼写（无对象成员调用、lock_guard 构造、省略
         *        template<> 的特化、constexpr 非常量初始化）全部由此家族
         *        产生，cl 编译通过的 TU 在引擎下照样失败（下游归因取证：
         *        方言家族与模块可用性正交）。编码透传宽容（源字面量内
         *        系统 ANSI 码页不可解码字节：MSVC 原样透传、clang 报
         *        "illegal character encoding"）是同门的第五类——消毒层
         *        （内存转义重解析）跑过之后仍残留的坏点由它诚实记名。
         *
         * 与模块分类学正交：模块不可用从不产生这四类拼写，方言失败也不
         * 点名模块工件，故排在模块分类器之后兜底。翻译层为无显式模板模式
         * 旗标的 cl 条目末尾补 /Zc:twoPhase-（MSVC 默认延迟解析的 clang-cl
         * 官方等效拼写，写进 compile_commands.json 可见），未实例化模板体
         * 内的三形状由此在重放侧与真实编译对齐；此处给残余（显式
         * /permissive- 条目、延迟解析射程外的形状）诚实记名——活代码形状
         * （cl 自身也拒）、类模板 static constexpr 成员、声明级特化规则均
         * 不在延迟解析射程内，工程可用 ccg config set clang-compile-flags
         * 显式加码。仅 cl 方言条目参与（argv 带 --driver-mode=cl）；GNU
         * 方言同一拼写保持原始首错。无匹配返回 ""（保留原始首错）。
         */
        [[nodiscard]]
        inline auto classify_dialect_diag_failure(
            const std::string&               first,
            const cg::clang::CompileCommand& cc) -> std::string
        {
            if (std::ranges::find(cc.argv, "--driver-mode=cl") == cc.argv.end())
            {
                return {};
            }
            const std::string_view text{first};
            if (text.find(
                    "call to non-static member function without an object "
                    "argument")
                != std::string_view::npos)
            {
                return std::format(
                    "msvc-permissive-unchecked-member-call: {} - legal under "
                    "MSVC's delayed template parsing (never-instantiated "
                    "template bodies); live-code shapes are rejected by cl "
                    "itself (C2352), recheck the spelling at the caret",
                    first);
            }
            if (text.find(
                    "no matching constructor for initialization of "
                    "'std::lock_guard")
                != std::string_view::npos)
            {
                return std::format(
                    "msvc-permissive-unchecked-ctor: {} - constructing a "
                    "lock_guard from a mismatched argument inside a "
                    "never-instantiated template is legal under MSVC "
                    "permissive "
                    "semantics",
                    first);
            }
            if (text.find("template specialization requires 'template<>'")
                != std::string_view::npos)
            {
                return std::format(
                    "msvc-permissive-lenient-specialization: {} - MSVC accepts "
                    "out-of-line definitions of class-template members without "
                    "the template<> introducer (lenient specialization rule); "
                    "delayed parsing cannot cover a declaration-level rule",
                    first);
            }
            if (text.find("must be initialized by a constant expression")
                != std::string_view::npos)
            {
                return std::format(
                    "msvc-permissive-unchecked-constexpr: {} - constexpr "
                    "initialized from a runtime value inside a template is "
                    "legal under MSVC permissive semantics; "
                    "-fdelayed-template-parsing covers function-template "
                    "bodies, "
                    "class-template static constexpr members stay checked at "
                    "the definition",
                    first);
            }
            if (text.find("illegal character encoding")
                != std::string_view::npos)
            {
                return std::format(
                    "msvc-lenient-source-encoding: {} - MSVC passes unmappable "
                    "system-ANSI-code-page sequences in literals through as "
                    "raw bytes while clang decodes the input charset strictly; "
                    "the in-memory encoding scrub (octal escapes) already ran "
                    "once and did not cover the remaining site (e.g. inside a "
                    "raw string) - fix the source bytes or narrow the literal",
                    first);
            }
            return {};
        }

        /**
         * @brief 良性错误类白名单：编译器报 Error 但 AST 完好（引擎照常
         *        产出完整可走查游标树）的错误家族。
         *
         * 命中规则（classify_diag_failure_ 的失败判定前拦截）：TU 有效
         * 且全部 Error 级诊断都命中本清单且在场家族的护栏全过 → 该 TU
         * 按成功索引（不进失败类），逐 TU 注记 + 汇总计数留痕——AST 不
         * 白白扔掉，留痕形式对齐 dialect_fixit/encoding_scrub。
         *
         * 家族分两档：
         * - 窄签名：拼写即指纹（稳定子串或全形正则），放行双条件只有
         *   "签名命中 + TU 有效"。这类错误全部经过镜像对照审计：错误
         *   在场版本与修复版本的各类型声明计数逐项相等（差异为 0 或
         *   修复自带的少量新声明），错误被编译器封在单个表达式节点内，
         *   声明收集与引用遍历不受影响。
         * - 宽签名：同一措辞族里良性与恶性变体共存（恶性变体=类型本体
         *   坏掉后下游连锁报同款错），必须叠家族护栏才可放行：
         *   solo（全错同形态，级联形态在物理上凑不齐"全部同拼写"）、
         *   max_per_tu（家族条数上限，单点病灶与系统性污染的分界）、
         *   distinct_lines（点状性近似：一行多错=语句级坍塌而非每错误
         *   一个恢复表达式的点状损伤）、off_type_decl_lines（错误不落
         *   类型定义行，实体级损伤的定位特征）。
         *
         * @internal 判定用"家族拼写稳定子串"或"全形正则"——诊断含成员
         *           名/对象名等可变段，精确匹配不可行（与
         *           classify_module_diag_failure 的子串分类同风格）。
         *           新增家族只在 benign_error_families 清单追加条目，
         *           护栏按需开位，判定逻辑零改动。保守边界：清单外任何
         *           错误、任何 Fatal 级诊断（包含链中断与"错误太多"风暴
         *           的标志，AST 必然截断）仍走失败路径；TU 无效（NULL，
         *           engine-no-tu）、走查崩溃（engine-visit-crash）永不
         *           适用——绝不能把真失败洗成成功。判定输入是被诊断上限
         *           （默认 8 条）截断后的收集清单，与失败分类同一口径：
         *           max_per_tu 护栏只有在诊断上限解除（环境变量
         *           CCG_DEBUG_DIAGS）时才构成实际约束，默认口径下收集
         *           条数已被截断到 8 以内。
         */
        struct BenignErrorFamily
        {
            std::string_view family; ///< 家族名（注记与摘要点名）
            std::string_view
                needle; ///< 诊断拼写的稳定子串（pattern 为空时启用）
            std::string_view
                     pattern; ///< ECMAScript 全形正则（needle 为空时启用）
            unsigned max_per_tu = 0; ///< 家族内每 TU 错误条数上限（0=不限）
            bool     solo = false; ///< 全错同形态：在场即要求全部错误同属本家族
            /// 点状性近似：本家族错误行两两不同（一行多错=语句级坍塌）。
            bool distinct_lines = false;
            bool off_type_decl_lines =
                false; ///< 错误行首 token 不得是类型定义关键字
        };

        inline constexpr BenignErrorFamily benign_error_families[] = {
            // 悬垂引用族：引用成员绑定生命周期更短的临时对象。
            // -Wno-everything 压不住的无旗标硬错误，但 -ast-dump 实测
            // 游标树完整产出，索引语义零损。子串同时覆盖 "shorter
            // than the lifetime of the member" 与 "...of the constructed
            // object" 两种尾部变体。
            {
                "dangling-reference-bind",
                "binds to a temporary object whose lifetime",
                {},
            },
            // const 字符指针落差族（窄签名，形状化三要素正则）：把
            // const 修饰的字符串字面量/字符指针传给裸可写字符指针形
            // 参。目标判定只认两种形状——目标本身就是裸字符指针，或
            // 目标是任意名字的别名、其 aka 展开必须是字符指针；不列
            // 举任何具体类型名，业务语料里的任何 typedef 别名一视同
            // 仁。三要素=目标形状 + aka 展开校验 + 来源必须是 const
            // 修饰的字符指针或字符数组；不满足三要素的普通参数错配
            // （如 int 形参收到 std::string）措辞相同也不放行。审计
            // 实证：错误全落在调用实参的 cv 限定转换处，被调函数声明
            // 与全部下游声明完好。
            {
                "const-char-ptr-drop",
                {},
                R"ccg(cannot initialize (?:a parameter|return object) of )ccg"
                R"ccg(type '(?:(?:wchar_t|char) \*'|[^']+' \(aka )ccg"
                R"ccg('(?:wchar_t|char)(?: const)? \*')ccg"
                R"ccg(\)) with an [lr]value of type )ccg"
                R"ccg('const (?:wchar_t|char)(?: \*|\[\d+\])')ccg",
            },
            // 右值 reinterpret_cast 族（窄签名，前缀）：对按值返回的
            // 临时量做 reinterpret_cast 到引用类型（标准要求操作数是
            // 左值，MSVC 沉默放行）。该措辞只在"目标是引用且操作数是
            // 右值"时产生，不含 reinterpret_cast 其余错误形态；每 TU
            // 单发、无连锁，恢复不产生恢复残渣声明。
            {
                "rvalue-reinterpret-cast",
                "reinterpret_cast from rvalue to reference type",
                {},
            },
            // 非 const 左值引用绑临时族（窄签名）：右值临时绑定到非
            // const 左值引用形参/被推断为引用的 auto（MSVC 扩展接受）。
            // 绑定检查在表达式层拒绝，恢复表达式兜住完整调用子树，
            // 成员调用与实参引用逐个保留，调用引用边零损失。
            {
                "nonconst-lvalue-ref-bind-temp",
                "cannot bind to a temporary",
                {},
            },
            // 依赖名缺 template 关键字族（窄签名）：两阶段解析下
            // X<...>::Name<args>(...) 缺 template 关键字被解析成比较
            // 表达式，实例化时语义查找补发此错并按模板恢复。实测每
            // TU 1-2 条且位于公共头内部，声明计数差 0.03% 量级（全部
            // 是有效实例化才有的次生模板特化）。
            {
                "missing-template-keyword",
                "missing 'template' keyword prior to dependent template name",
                {},
            },
            // 表达式层转换二义族（宽签名 + 三闸门）：某 JSON 库的 Value
            // 类型同时提供 Int/Int64 构造，long 实参两者优劣完全一样被
            // 拒。全形
            // 正则锚定头一个词 "conversion from"，与实体级二义
            // （"reference to 'X' is ambiguous"，名字查找层、语句整体
            // 被丢弃、必然级联 use-of-undeclared）在拼写与损伤层级上
            // 双重分野。solo=级联形态物理上凑不齐"全部同拼写"；条数
            // 上限 16=单点病灶（第三方库构造函数集局部特性）与系统性
            // 污染的分界；无 fatal 由 Fatal 级一刀切护栏承担。
            {
                "expr-conversion-ambiguous",
                {},
                R"ccg(^conversion from .* to .* is ambiguous$)ccg",
                16,
                true,
            },
            // std::byte 名字二义族（窄签名）：rpcndr.h 的全局 typedef
            // unsigned char byte 与 std::byte 同时在场且裸用点两者均
            // 可见时报此错。名字锚定有公开出处——rpcndr.h 是 Windows SDK
            // 系统头，byte 撞名属公开平台事实而非语料专名；该措辞形状
            // 与标准库冲突分类无法按文本分野，锚定名字是唯一窄化手段。
            // 实测错误在场版本反而多出全部 std::byte
            // 声明可供索引（宏修复路线对索引是减法），业务声明零变化。
            // 与两套标准库冲突分类的拼写判据（"reference to '" + "is
            // ambiguous"）重叠，但良性判定在前且后者需错误数下界 10
            // （默认诊断上限 8 下不可达），两路不冲突。
            {
                "byte-name-ambiguous",
                "reference to 'byte' is ambiguous",
                {},
            },
            // 类外特化缺引入符族（窄签名）：__declspec(selectany) 静态
            // 成员的类外定义缺 template<> 引入符。该诊断自带 FixIt，
            // 优先走诊断驱动改写（成功则零错误）；改写不适用（无
            // FixIt/非 cl 方言）时残余错误由此家族兜底。错误在场版本
            // 的声明计数反而略多（特化链被完整实例化）。
            {
                "template-spec-introducer",
                "template specialization requires 'template<>'",
                {},
            },
            // selectany 链接性族（窄签名）：selectany 只允许作用于具外
            // 链接的数据项，模板特化静态成员形态被拒。声明层零损伤
            // （+0.034% 为模板实例化链自带），与上一族同源场景。
            {
                "selectany-data-item",
                "'selectany' can only be applied to data items with "
                "external linkage",
                {},
            },
            // 无匹配函数形态族（窄签名，全形正则）：仅匹配
            // "no matching function '名'" 拼写（函数名紧跟引号）。
            // 硬边界：重载决议失败的主形态 "no matching function for
            // call to '名'" 及成员形态 "no matching member function
            // for call to '名'" 绝不进白名单——真致命错误（重载崩塌、
            // SFINAE 失效）与其良性变体同拼写，无法按文本分野，正则
            // 的引号位置恰好把 for-call-to 形态排除在外。
            {
                "no-matching-function-form",
                {},
                R"ccg(no matching function '.*')ccg",
            },
            // 枚举初始化隐式转换族（宽签名）：枚举类枚举器的初始化器
            // 直接用另一枚举类的值（未做 static_cast 到底层整型）。
            // 编译器恢复策略=记诊断、丢弃初始化表达式、保留枚举声明
            // 与全部枚举器（仅缺编译期常量值，索引不消费该值）；五类
            // 声明计数逐项零差，下游以该枚举为形参/成员/variant 模板
            // 实参的 10 处声明全部在场。
            {
                "enum-init-implicit-convert",
                {},
                R"ccg(value of type '.*' is not implicitly convertible to )ccg"
                R"ccg('.*')ccg",
            },
            // 无可行转换族（宽签名 + 五重护栏）：跨库字符串类之间的
            // 隐式转换链被拒（MSVC 经扩展的转换操作符链接受）。同一
            // 措辞在"类型本体坏掉"场景同样出现（模板实例化失败后所有
            // 用到它的初始化连锁报此错），五重护栏分野：TU 有效（分类
            // 器前置门）+ 家族条数 ≤10 + 点状性（每错误一个恢复表达式
            // 的近似=错误行两两不同，一行多错即语句级坍塌）+ 无 fatal
            // 伴生（Fatal 级一刀切护栏）+ 错误不落类型定义行（行首
            // token 不得是 class/struct/enum/union/template/typedef/
            // using）。
            {
                "no-viable-conversion",
                "no viable conversion from ",
                {},
                10,
                false,
                true,
                true,
            },
            // 字面量编码孤儿字节族（窄签名）：GBK 源文件的中文字面量
            // 被按 UTF-8 误读时报此错。只污染字面量内容字节，声明级
            // 索引安全（实测 11/11 函数在场）。签名收窄到 string
            // literal 形态：文件级编码错误（整文件不可解码）是另一种
            // 损伤，不并入本条。
            {
                "illegal-encoding-literal",
                "illegal character encoding in string literal",
                {},
            },
        };

        /**
         * @brief 家族正则的进程级编译缓存（表序对齐）。
         *
         * @internal needle 家族的槽位保持默认构造（空正则，永不交
         *           匹配）；首调一次编译，之后只读共享（const 匹配
         *           线程安全）。良性判定只发生在带错 TU 上（稀有路
         *           径），编译成本一次性。
         */
        [[nodiscard]]
        inline auto benign_family_regex(std::size_t index) -> const std::regex&
        {
            static const std::vector<std::regex> cache = []
            {
                std::vector<std::regex> out(std::size(benign_error_families));
                for (std::size_t k = 0; k < out.size(); ++k)
                {
                    if (!benign_error_families[k].pattern.empty())
                    {
                        out[k] = std::regex(
                            std::string{benign_error_families[k].pattern});
                    }
                }
                return out;
            }();
            return cache[index];
        }

        /** @brief 诊断拼写命中的良性家族名；未命中返回空串。 */
        [[nodiscard]]
        inline auto benign_error_family_of(const std::string& spelling)
            -> std::string_view
        {
            for (std::size_t k = 0; k < std::size(benign_error_families); ++k)
            {
                const BenignErrorFamily& fam = benign_error_families[k];
                if (!fam.needle.empty())
                {
                    if (spelling.find(fam.needle) != std::string::npos)
                    {
                        return fam.family;
                    }
                }
                else if (std::regex_search(spelling, benign_family_regex(k)))
                {
                    return fam.family;
                }
            }
            return {};
        }

        /**
         * @brief 诊断定位行是否以类型定义关键字起始。
         *
         * 宽签名家族的"错误不落类型定义行"护栏：点状表达式错误所在
         * 行的首 token 是被初始化的名字或类型名，而实体级损伤（枚举
         * 器/成员/特化的定义点坏死）落在定义行上——行首 token 是
         * class/struct/enum/union/template/typedef/using 之一。定位
         * 缺失、行号越界或文件读不到时按"在定义行"处理（保守方向：
         * 宁可拒绝良性，不放行存疑 TU）。
         *
         * @internal file_cache 缓存同一次判定内的重复文件整读（每 TU
         *           至多 8 条诊断，最坏 8 次；头文件可达兆级字节）。
         */
        [[nodiscard]]
        inline auto on_type_definition_line(
            const cg::clang::Diagnostic&      d,
            cg::util::StringMap<std::string>& file_cache) -> bool
        {
            if (d.location.file.empty() || d.location.line == 0)
            {
                return true;
            }
            const auto [it, inserted] = file_cache.try_emplace(d.location.file);
            if (inserted)
            {
                it->second = cg::clang::read_source(d.location.file);
            }
            const std::string& src = it->second;
            if (src.empty())
            {
                return true; // 读不到（或物理空文件，不可能承载诊断）：存疑拒绝
            }
            std::size_t at = 0;
            unsigned    seen = 1;
            while (at < src.size() && seen < d.location.line)
            {
                if (src[at] == '\n')
                {
                    ++seen;
                }
                ++at;
            }
            if (seen < d.location.line)
            {
                return true;
            }
            const std::size_t      end = src.find('\n', at);
            const std::string_view line{
                src.data() + at,
                (end == std::string::npos ? src.size() : end) - at};
            const std::size_t b = line.find_first_not_of(" \t\r");
            if (b == std::string_view::npos)
            {
                return false; // 空白行不可能是类型定义行
            }
            const std::size_t      e = line.find_first_of(" \t\r\n<({;:", b);
            const std::string_view word = line.substr(
                b,
                (e == std::string_view::npos ? line.size() : e) - b);
            constexpr std::string_view keywords[] = {
                "class",
                "struct",
                "enum",
                "union",
                "template",
                "typedef",
                "using"};
            for (const std::string_view kw : keywords)
            {
                if (word == kw)
                {
                    return true;
                }
            }
            return false;
        }

        /**
         * @brief 全部 Error 级诊断是否都命中良性白名单且在场家族护栏
         *        全过。
         *
         * 空清单返回 false（无诊断走正常成功路径，不产生注记）；任何
         * 一条未命中、出现 Fatal 级诊断或任一护栏失败即 false（混合
         * 错误按失败处理）。Fatal 级一刀切：包含链中断与错误风暴的
         * AST 必然截断，良性语义对其不适用（这也承担各家族"无 fatal
         * 伴生"护栏）。
         */
        [[nodiscard]]
        inline auto all_errors_benign(
            const std::vector<cg::clang::Diagnostic>& errors) -> bool
        {
            if (errors.empty())
            {
                return false;
            }
            std::vector<std::string_view> matched;
            matched.reserve(errors.size());
            for (const cg::clang::Diagnostic& d : errors)
            {
                if (d.severity != cg::clang::DiagSeverity::Error)
                {
                    return false;
                }
                const std::string_view fam = benign_error_family_of(d.spelling);
                if (fam.empty())
                {
                    return false;
                }
                matched.push_back(fam);
            }
            cg::util::StringMap<std::string> sniff_cache;
            for (const BenignErrorFamily& fam : benign_error_families)
            {
                const std::size_t n = static_cast<std::size_t>(
                    std::ranges::count(matched, fam.family));
                if (n == 0)
                {
                    continue;
                }
                if (fam.solo && n != matched.size())
                {
                    return false; // 全错同形态：混入其他家族即拒
                }
                if (fam.max_per_tu != 0 && n > fam.max_per_tu)
                {
                    return false; // 家族条数越界=系统性污染形态
                }
                if (fam.distinct_lines || fam.off_type_decl_lines)
                {
                    for (std::size_t i = 0; i < errors.size(); ++i)
                    {
                        if (matched[i] != fam.family)
                        {
                            continue;
                        }
                        if (fam.off_type_decl_lines
                            && on_type_definition_line(errors[i], sniff_cache))
                        {
                            return false;
                        }
                        if (!fam.distinct_lines)
                        {
                            continue;
                        }
                        for (std::size_t j = i + 1; j < errors.size(); ++j)
                        {
                            if (matched[j] == fam.family
                                && errors[i].location.line
                                       == errors[j].location.line
                                && errors[i].location.file
                                       == errors[j].location.file)
                            {
                                return false; // 一行多错=语句级坍塌形态
                            }
                        }
                    }
                }
            }
            return true;
        }

        /**
         * @brief 良性注记的家族名汇总：按首现序去重、逗号连接。
         *
         * 单家族 TU 的输出与逐家族直名完全一致（既有注记格式兼容）；
         * 多家族混批（全部命中白名单）时完整点名每个在场家族。
         */
        [[nodiscard]]
        inline auto benign_error_family_summary(
            const std::vector<cg::clang::Diagnostic>& errors) -> std::string
        {
            std::string out;
            for (const cg::clang::Diagnostic& d : errors)
            {
                const std::string_view fam = benign_error_family_of(d.spelling);
                if (fam.empty() || out.find(fam) != std::string::npos)
                {
                    continue;
                }
                if (!out.empty())
                {
                    out += ", ";
                }
                out.append(fam);
            }
            return out;
        }

        /**
         * @brief 判定 TU 的 authored 文本是否携带命名模块导入。
         *
         * 喂给缺失类只适用于它们——头单元导入降级为包含、无喂给也能解析。
         * 只在无喂给 TU 的硬失败路径上运行，绝不进快乐路径。
         *
         * @internal
         * 源文本放具名缓冲 src 而非调用点临时对象：扫描器返回指向该文本
         * 内部的 string_view（悬垂 string_view 的教训，MSVC 调试堆实证）。
         */
        [[nodiscard]]
        inline auto classifies_as_feed_absent(
            const cg::clang::CompileCommand& cc) -> bool
        {
            const std::string src = cg::clang::read_source(cc.file);
            if (src.empty())
            {
                return false;
            }
            for (const auto& site : cg::clang::scan_import_decls(src))
            {
                if (!site.is_header)
                {
                    return true;
                }
            }
            return false;
        }

        /**
         * @brief 存储失败文本的命名类（模块分类学前缀，经典诊断归
         *        "parse-failed"）——摘要的聚合键。
         *
         * @internal 类清单除模块分类学外还含引擎故障类：解析引擎在遍历中途
         * 自身出错（engine-visit-crash）与防御性无 TU 契约（engine-no-tu），
         * 以及 cl 方言 permissive 语义四类（msvc-permissive- 前缀，见
         * classify_dialect_diag_failure）与 PCH 文本回退后仍失败的
         * pch-fallback-failed（与纯 pch-unusable 分账）。
         */
        [[nodiscard]]
        inline auto failure_class_of(const std::string& failure)
            -> std::string_view
        {
            constexpr std::string_view classes[] = {
                "module-bmi-missing",
                "bmi-config-mismatch",
                "module-not-found",
                "partition-not-fed",
                "two-stdlib-clash",
                "stale-cascade-crash",
                "std-bmi-build-failed",
                "module-build-failed",
                "module-dag-cycle",
                "module-attachment-conflict",
                "module-feeds-absent",
                "self-build-unavailable",
                "engine-visit-crash",
                "engine-no-tu",
                "pch-unusable",
                "pch-fallback-failed",
                "pch-missing",
                "pch-rejected",
                "pch-build-failed",
                "pch-producer-missing",
                "msvc-permissive-unchecked-member-call",
                "msvc-permissive-unchecked-ctor",
                "msvc-permissive-lenient-specialization",
                "msvc-permissive-unchecked-constexpr",
                "msvc-lenient-source-encoding"};
            for (const std::string_view cls : classes)
            {
                if (failure.starts_with(cls))
                {
                    return cls;
                }
            }
            return "parse-failed";
        }

        /**
         * @brief 瞬时失败类：重试有意义的命名失败（其余类在输入不变时必然
         *        以同一原因再失败）。
         *
         * @internal
         * 模块构建/自建失败、引擎走查崩溃与过期 BMI 级联崩溃都可能由一次
         * 短暂的外部状态造成（并发构建、过期工件）；其余模块分类学与
         * parse-failed 视为"输入不变即确定"，只由世界状态变化或 --force
         * 触发重试。
         */
        [[nodiscard]]
        inline auto is_transient_failure_class(std::string_view cls) -> bool
        {
            return cls == "std-bmi-build-failed" || cls == "module-build-failed"
                   || cls == "self-build-unavailable"
                   || cls == "stale-cascade-crash"
                   || cls == "engine-visit-crash" || cls == "pch-build-failed"
                   || cls == "pch-rejected" || cls == "pch-missing";
        }
    } // namespace detail
} // namespace cg::graph
