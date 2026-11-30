/**
 * @module cg.clang.bmi.switches
 *
 * @brief 命令行开关处理：MSVC 模块开关的归类与剥除、记录 argv 的模块
 * 重放、强制包含剥除、PCM 语言选项轴。
 */
export module cg.clang.bmi.switches;

import std;
import cg.util;
import cg.clang.capi;
import cg.clang.compile_db;
import cg.clang.bmi.model;

export namespace cg::clang
{

    namespace detail
    {

        /**
         * @brief gnu 模式 std 值的 cl 方言 /std: 拼写。
         *
         * @internal c++20 精确映射；严格更新者映射 /std:c++latest（= clang 23
         * cc1 的 c++2d；c++latest 链干净构建自己的 std.pcm）。/std:c++23 在
         * cl 模式不存在——它只被诊断成良性的未用参数告警，TU 却静默落到
         * c++14 默认、模块语法死掉（"unknown type name 'import'"）——故绝不
         * 发出它。
         *
         * @return (cl 拼写, gnu 孪生)。
         */
        [[nodiscard]]
        auto cl_std_of(const std::string& std_value)
            -> std::pair<std::string, std::string>
        {
            if (std_value == "c++20" || std_value == "c++2a")
            {
                return {"/std:c++20", "c++20"};
            }
            return {"/std:c++latest", "c++2d"};
        }

        /**
         * @brief /reference 值（"name=path.ifc" 或裸 "path.ifc"）的模块名。
         *
         * 无名字部分时以文件主干推断（与 cl 从 .ifc 文件名推模块名同义）；
         * 永不保留 .ifc 路径——clang 读不了 .ifc，喂给一律走影子 pcm。
         */
        [[nodiscard]]
        auto reference_module_name(std::string_view value) -> std::string
        {
            // "name=path" 形态：名字部分原样——模块名可以合法含点（std.compat、
            // mod.part），绝不截主干、绝不剥路径（名字部分本就不含路径分隔）。
            const std::size_t eq = value.find('=');
            if (eq != std::string_view::npos)
            {
                return std::string{value.substr(0, eq)};
            }
            // 裸 path 形态：以文件主干推断（与 cl 从 .ifc
            // 文件名推模块名同义）。
            std::string_view  name = value;
            const std::size_t slash = name.find_last_of("/\\");
            if (slash != std::string_view::npos)
            {
                name = name.substr(slash + 1);
            }
            const std::size_t dot = name.find_last_of('.');
            if (dot != std::string_view::npos && dot > 0)
            {
                name = name.substr(0, dot);
            }
            return std::string{name};
        }

        /**
         * @brief MSVC 模块开关规范拼写清单的本层视图（真实存储在
         * cg::util::msvcswitch 单点清单）。
         *
         * @internal single 是无值单 token（TU 性质标记）；valued 是带值开关
         * （两段式 "X 值" 与冒号连写 "X:value" 都算）。拼写按 MSBuild 规范
         * 记录；消费判定（msvc_module_switch_classify）大小写不敏感、'/' 与
         * '-' 前缀等价。名单全仓只此一份（cg.util.msvcswitch）：翻译层
         * （cg.msbuild.translate 的分值开关投影，cdb 成对保留的写入面）、
         * BMI 剥离层（本文件的 strip_msvc_module_switches）与 PCH 影子重放
         * （clang.pch.ixx 的 replay_argv）都读它，杜绝独立维护漂移——
         * /sourceDependencies 曾只在 PCH 侧被认识、/exportHeader 两边都没有
         * （参数逃逸复盘暴露的结构性缺口，两份清单自此合一，后又上提单点）。
         * 此处保留本层别名只为消费点就近可读，指向单点存储、绝不复制内容。
         */
        inline constexpr std::span<const std::string_view>
            msvc_module_single_switches{cg::util::msvcswitch::single};

        inline constexpr std::span<const std::string_view>
            msvc_module_valued_switches{cg::util::msvcswitch::valued};

        /**
         * @brief 判定 token 属于哪种 MSVC 模块开关（共享清单的唯一读法）。
         *
         * @param token 原始 token（可带 '/' 或 '-' 前缀、任意 ASCII 大小写、
         * 冒号连写值段）。
         */
        [[nodiscard]]
        auto msvc_module_switch_classify(std::string_view token)
            -> MsvcSwitchMatch
        {
            MsvcSwitchMatch m;
            if (token.size() < 2
                || (token.front() != '/' && token.front() != '-'))
            {
                return m;
            }
            std::string_view spelling = token.substr(1);
            if (const std::size_t colon = spelling.find(':');
                colon != std::string_view::npos)
            {
                m.joined_value = spelling.substr(colon + 1);
                spelling = spelling.substr(0, colon);
                m.joined = true;
            }
            // 名字 ASCII 大小写不敏感比对（cl 选项本身大小写不敏感；清单按
            // MSBuild 规范拼写，这里放宽是为手写 cdb 的健壮性）。
            if (!m.joined)
            {
                for (const std::string_view f : msvc_module_single_switches)
                {
                    if (cg::util::ascii_iequals(spelling, f))
                    {
                        m.kind = MsvcModuleSwitchKind::single;
                        m.canonical = f;
                        return m;
                    }
                }
            }
            for (const std::string_view f : msvc_module_valued_switches)
            {
                if (cg::util::ascii_iequals(spelling, f))
                {
                    m.kind = MsvcModuleSwitchKind::valued;
                    m.canonical = f;
                    return m;
                }
            }
            return m;
        }

        /**
         * @brief 从记录 argv 剥除 MSVC 模块开关（只剥、绝不译成 clang 参数）。
         *
         * 单 token：/interface /internalPartition（TU 性质由 P1689 扫描发现，
         * -x c++-module 由各消费点自行追加）。连值（两段式 "X 值" 与冒号连写
         * "X:value" 都兼容）：/ifcOutput /scanDependencies /sourceDependencies
         * /exportHeader /ifcSearchDir /reference——产物位置由 DAG 节点 pcm
         * 命名、喂给按闭包注入、.ifc 目录异格式不可搜索，全部不进入 clang
         * 家工具的 argv。翻译层修复后 cdb 中两段式带值（开关与值成对保留、
         * 剥离层与写入面共享同一份名单）；值缺席的裸拼写仍是防御面（手写
         * 或历史 cdb），本函数对两种形态都成对剥除、绝不剥一半留一半。
         * /sourceDependencies 是 MSBuild 的编译趟依赖直出开关、/exportHeader
         * 是头文件单元产物开关，两者与扫描趟的 /scanDependencies 同族。
         * /reference 的名字记账进 references。拼写归属由
         * msvc_module_switch_classify 对共享清单判定（前缀 '/' 与 '-' 等价、
         * ASCII 大小写不敏感）。
         */
        [[nodiscard]]
        auto strip_msvc_module_switches(const std::vector<std::string>& argv)
            -> MsvcModuleStrip
        {
            MsvcModuleStrip out;
            out.argv.reserve(argv.size());
            for (std::size_t i = 0; i < argv.size(); ++i)
            {
                const std::string&    t = argv[i];
                const MsvcSwitchMatch m = msvc_module_switch_classify(t);
                if (m.kind == MsvcModuleSwitchKind::none)
                {
                    out.argv.push_back(t);
                    continue;
                }
                out.stripped = true;
                if (m.kind == MsvcModuleSwitchKind::valued)
                {
                    std::string value;
                    if (m.joined)
                    {
                        value = std::string{m.joined_value};
                    }
                    else if (cg::clang::detail::cl_value_follows(argv, i))
                    {
                        // 两段式：值 token 一并吞掉。分写值守卫（cl 型单点，
                        // 见 compile_db 的守卫族）：以 '/' 或 '-' 开头的下一个
                        // token 是旗标（cl 世界的路径值带盘符，不以 '/'
                        // 开头）， 裸开关绝不吞它。
                        value = argv[++i];
                    }
                    if (m.canonical == "reference" && !value.empty())
                    {
                        const std::string name = reference_module_name(value);
                        if (!name.empty())
                        {
                            cg::util::push_unique(out.references, name);
                        }
                    }
                }
            }
            return out;
        }

        /**
         * @brief 接口 BMI 重放命令的参数向量组装（不含引擎可执行路径）。
         *
         * @internal 参数向量绝不携带引擎路径：run_tool 的首参（进程可执行
         * 栏）已携带它，run_process 又把它拼成命令行首 token（"exe" + 参
         * 数）——参数向量里再出现一份引擎路径，clang 就会见到双份 .exe，
         * 第二份是真实存在的文件、被当作额外输入；MSBuild 记录的 .ixx 命
         * 令必带 /TP（把一切输入当 C++ 源码），双输入与追加的 -clang:-o 相
         * 遇即报 cannot specify -o when generating multiple output files
         * （参数逃逸真凶）。recorded_stripped 非空时以剥离后的记录 argv 为权
         * 威（其中无 -std=/-std: 时按方言补一份），否则按方言合成基线；
         * dep_feeds 的每个依赖以 -fmodule-file=名=pcm 追加。源文件与输出参
         * 数由调用方追加（canonical 哈希因此覆盖"到依赖喂给为止"的前缀）。
         *
         * @param recorded_stripped 剥离后的记录 argv（无记录权威时传空指针）。
         * @param dialect_cl cl 方言为真（clang-cl 重放）。
         * @param cl_std cl 方言的 std 拼写（如 /std:c++20）。
         * @param std_value gnu 方言的 std 值（如 c++20）。
         * @param langopt_axes gnu 方言的语言轴旗标。
         * @param cl_base cl 方言合成基线（driver-mode/EHsc/std 已在函数内
         * 先行压入，基线中的重复项跳过）。
         * @param gnu_base gnu 方言合成基线（-std= 已由函数压入，跳过）。
         * @param dep_feeds 依赖闭包的 (模块名, pcm 路径) 对。
         */
        [[nodiscard]]
        auto bmi_replay_argv(
            const MsvcModuleStrip*          recorded_stripped,
            bool                            dialect_cl,
            std::string_view                cl_std,
            std::string_view                std_value,
            const std::vector<std::string>& langopt_axes,
            const std::vector<std::string>& cl_base,
            const std::vector<std::string>& gnu_base,
            const std::vector<std::pair<std::string, std::string>>& dep_feeds)
            -> std::vector<std::string>
        {
            std::vector<std::string> argv;
            if (recorded_stripped != nullptr)
            {
                argv.insert(
                    argv.end(),
                    recorded_stripped->argv.begin(),
                    recorded_stripped->argv.end());
                if (std::ranges::find_if(
                        argv,
                        [](const std::string& a)
                        {
                            return a.starts_with("-std=")
                                   || a.starts_with("/std:");
                        })
                    == argv.end())
                {
                    if (dialect_cl)
                    {
                        argv.emplace_back(cl_std);
                    }
                    else
                    {
                        argv.emplace_back(std::format("-std={}", std_value));
                    }
                }
            }
            else if (dialect_cl)
            {
                argv.emplace_back("--driver-mode=cl");
                argv.emplace_back("/EHsc");
                argv.emplace_back(cl_std);
                for (const std::string& a : cl_base)
                {
                    if (a == "--driver-mode=cl" || a == "/EHsc" || a == cl_std)
                    {
                        continue;
                    }
                    argv.push_back(a);
                }
            }
            else
            {
                argv.emplace_back(std::format("-std={}", std_value));
                for (const std::string& axis : langopt_axes)
                {
                    argv.push_back(axis);
                }
                for (const std::string& a : gnu_base)
                {
                    if (a.starts_with("-std="))
                    {
                        continue;
                    }
                    argv.push_back(a);
                }
            }
            argv.emplace_back("-x");
            argv.emplace_back("c++-module");
            argv.emplace_back("--precompile-reduced-bmi");
            for (const auto& [dep, pcm] : dep_feeds)
            {
                argv.emplace_back(std::format("-fmodule-file={}={}", dep, pcm));
            }
            return argv;
        }

        /**
         * @brief 从模块单元的重放 argv 剥除文本强制包含（只剥、绝不改写）。
         *
         * 文本强制包含会把头内容注到翻译单元最前——先于 module 声明，clang
         * 对此硬错误（module declaration must occur at the start of the
         * translation unit，含注解-only 的空伞头同样触发）。序列化 PCH 不受
         * 此限（ASTReader 附件路径），因此剥的是文本形态：gnu 方言的转发
         * 对 "-Xclang -include -Xclang 值"（装载层绕开隐式 .pch 加载的改写
         * 形态）与裸 "-include 值"/"-include=值"；cl 方言的 "/FI 值" 与
         * "/FI值"（两段式与冒号无关的连写，前缀 '/'/'-' 等价、ASCII 大小写
         * 不敏感，与模块开关剥离同口径）。"-Xclang -include-pch" 是序列化
         * PCH 通道，不属于本剥离面——它由 PCH 规划注入或回退剥离。
         */
        /**
         * @brief token 是否为 '/' 或 '-' 前缀的 cl 旗标（名字大小写从宽）。
         *
         * @return 命中时携带连写值段（无尾值为空串）；不命中时无值。
         */
        [[nodiscard]]
        inline auto cl_joined_flag_value(
            const std::string& t,
            std::string_view   name) -> std::optional<std::string>
        {
            if (t.size() < name.size() + 1 || (t[0] != '/' && t[0] != '-'))
            {
                return std::nullopt;
            }
            if (!cg::util::ascii_iequals(
                    std::string_view{t}.substr(1, name.size()),
                    name))
            {
                return std::nullopt;
            }
            if (t.size() > name.size() + 1)
            {
                return t.substr(name.size() + 1);
            }
            return std::string{};
        }

        [[nodiscard]]
        auto strip_module_text_forced_includes(
            const std::vector<std::string>& argv) -> ForcedIncludeStrip
        {
            ForcedIncludeStrip out;
            out.argv.reserve(argv.size());
            for (std::size_t i = 0; i < argv.size();)
            {
                const std::string& t = argv[i];
                // 转发对 "-Xclang -include"（值形态 "-Xclang 值" 或裸 "值"，
                // 装载层恒用前者；值缺席的悬挂对也一并剥除）。
                if (t == "-Xclang" && i + 1 < argv.size()
                    && argv[i + 1] == "-include")
                {
                    i += 2;
                    if (i + 1 < argv.size() && argv[i] == "-Xclang")
                    {
                        out.removed.push_back(argv[i + 1]);
                        i += 2;
                    }
                    else if (
                        i < argv.size()
                        && !cg::clang::detail::is_gnu_flag_token(argv[i]))
                    {
                        out.removed.push_back(argv[i]);
                        ++i;
                    }
                    continue;
                }
                // 裸 gnu 形态（记录条目未走 PCH 感知解析时原样保留的形状）。
                if (t == "-include")
                {
                    if (cg::clang::detail::gnu_value_follows(argv, i))
                    {
                        out.removed.push_back(argv[i + 1]);
                        i += 2;
                    }
                    else
                    {
                        ++i; // 值缺席的裸旗标：剥 token 不记名
                    }
                    continue;
                }
                if (t.starts_with("-include="))
                {
                    out.removed.push_back(t.substr(9));
                    ++i;
                    continue;
                }
                // cl 形态 "/FI 值" 与 "/FI值"（两段式的值以 '/'、'-' 开头判定
                // 为旗标（cl 型守卫单点），绝不吞）。连写形态按前缀分治：
                // '/' 前缀无 gnu 命名空间冲突，名字大小写从宽（与模块开关
                // 剥离同口径）；'-' 前缀连写必须精确大写 "FI"——cl 的 '-' 与
                // '/' 前缀等价但选项名大小写敏感，小写 "-fi..." 连写落进
                // gnu 家 -f 旗标命名空间（-finput-charset=GBK 曾被当
                // "-FI nput-charset=GBK" 吞掉，模块单元从此按 UTF-8 解析
                // GBK 源码）；两段式为整 token 精确比对、无撞名面，'/' 与
                // '-' 双前缀保留。
                std::optional<std::string> fi = cl_joined_flag_value(t, "FI");
                if (fi.has_value()
                    && (fi->empty() || t[0] == '/'
                        || t.compare(1, 2, "FI") == 0))
                {
                    if (!fi->empty())
                    {
                        out.removed.push_back(std::move(*fi));
                        ++i;
                    }
                    else if (cg::clang::detail::cl_value_follows(argv, i))
                    {
                        out.removed.push_back(argv[i + 1]);
                        i += 2;
                    }
                    else
                    {
                        ++i; // 值缺席的裸旗标：剥 token 不记名
                    }
                    continue;
                }
                out.argv.push_back(t);
                ++i;
            }
            return out;
        }

        /**
         * @brief 记录 argv 可能携带的 PCM 语言选项轴白名单（编译数据库路线）。
         *
         * @internal
         * 其 cc1 形态落入 clang LangOptions 模块兼容身份的驱动器 flag 白名
         * 单。不带某 flag 产出的 std/BMI 不能被带着该 flag 记录的 TU import
         * ——clang 在 import 处拒绝 pcm（"configuration mismatch" AST-read 失
         * 败，在 -fms-extensions 形状上实测）。db 路线上记录 argv 是权威，
         * 故 ccg 自己合成的一切 argv（std pcm 生产、无权威单元的基线）必须
         * 携带相同轴，否则链给自己的记录命令喂一个不匹配的 std。
         * 依据（clang 源码，LangOptions.def 与 ASTReader 的语言选项校验）：
         * 模块文件恰好序列化未标记 Benign 的 LangOptions 条目、并在读取时
         * 校验它们——Benign 条目被 resetNonModularOptions 重置、从不比较。
         * 白名单命名对 C++ 模块构建要紧、且 CMake 式构建整树统一施加的非
         * Benign 条目的驱动器拼写：-fms-extensions（MicrosoftExt）、
         * -fms-compatibility（MSVCCompat）、-fms-compatibility-version=V
         * （MSCompatibilityVersion——唯一的值轴，按 flag 前缀匹配并整段捕
         * 获）、-fdelayed-template-parsing（clang 表中 Benign——保守保留为
         * 额外轴：整树统一记录它的构建仍干净分组，一个多余的 std 变体远比
         * 静默混形状便宜）、-frtti（RTTI）、-fexceptions（Exceptions/
         * CXXExceptions）、-fshort-wchar（WCharSize/WCharIsSigned）、
         * -fchar8_t（Char8）。不在内：宏（-D）与路径（-I/-isystem）选项
         * （它们整形预处理器、不整形 pcm 身份）与 -std（它骑自己的记录值
         * 轴）。按 TOKEN 匹配：条目精确相等，唯独以 '=' 结尾的条目匹配任意
         * 值延续（整 token 含值才是向量携带的）。
         */
        inline constexpr std::string_view PCM_LANGOPT_AXES[] = {
            "-fms-extensions",
            "-fno-ms-extensions",
            "-fms-compatibility",
            "-fno-ms-compatibility",
            "-fms-compatibility-version=",
            "-fdelayed-template-parsing",
            "-fno-delayed-template-parsing",
            "-frtti",
            "-fno-rtti",
            "-fexceptions",
            "-fno-exceptions",
            "-fshort-wchar",
            "-fchar8_t",
            "-fno-char8_t",
        };

    } // namespace detail

    /**
     * @brief 一个 argv 的 PCM 语言选项向量：argv 携带的每个白名单 token
     * （值拼写整段），去重排序——db 路线 std 变体拆分的组键。
     *
     * 全同向量的数据库坍缩为统一 flag 世界的单组；单元记录不同向量的
     * 数据库拆分，每组的趟（std pcm 生产、合成基线、消费者增强）恰好
     * 携带该组向量的轴。导出给 CLI 路由层做分组。
     */
    [[nodiscard]]
    auto pcm_langopt_vector(const std::vector<std::string>& argv)
        -> std::vector<std::string>
    {
        std::vector<std::string> hits;
        for (const std::string& arg : argv)
        {
            for (const std::string_view axis : detail::PCM_LANGOPT_AXES)
            {
                const bool hit =
                    arg == axis
                    || (axis.ends_with('=') && arg.starts_with(axis));
                if (hit)
                {
                    cg::util::push_unique(hits, arg);
                    break;
                }
            }
        }
        std::ranges::sort(hits);
        return hits;
    }

} // namespace cg::clang
