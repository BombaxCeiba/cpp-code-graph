/**
 * @module cg.clang.bmi.model
 *
 * @brief BMI 自建缓存的纯数据模型：标准库模块源、扫描规则、清单条目、
 * 自建选项与结果、依赖图节点、标准库构建上下文、扫描旗标基座、
 * 层内构建任务等全部结构体与枚举，以及流水线各段共用的引擎事实。
 */
export module cg.clang.bmi.model;

import std;
import cg.util;
import cg.clang.capi;
import cg.clang.compile_db;

export namespace cg::clang
{

    /**
     * @brief 一个标准库实现提供的 std 模块源（发现结果）。
     *
     * @internal 生产者布线 flag（扁平 argv 尾巴，如 modules json 声明的
     * -isystem 对）；消费者解析骑驱动器补充项。toolset_id 是折进配置键
     * 的工具链身份；note 在标准库实现为空（未发现）时给人看解释。
     */
    struct StdModuleSource
    {
        std::string stdlib_impl; // "libc++" | "libstdc++" | "msvc-stl" | …
        std::string std_path;    // 绝对 std 模块接口源
        std::string compat_path; // 绝对 std.compat 源，无则 ""
        std::vector<std::string> wiring;
        std::string              toolset_id; // 折进配置键的工具链身份
        std::string              note;       // stdlib_impl 为空时的人类解释
    };

    /** @brief 一条 P1689 规则（每翻译单元）。 */
    struct ScanProvide
    {
        std::string name;   // 逻辑名，分区携带 "mod:part"
        std::string source; // 绝对接口源路径
        bool        is_interface = true;
    };

    struct ScanRequire
    {
        std::string name;
        std::string source{}; // 扫描器无法归属时为 ""
    };

    struct ScanRule
    {
        std::vector<ScanProvide> provides;
        std::vector<ScanRequire> requires_names;
        /**
         * @brief 归属翻译单元（规范路径）。
         *
         * @internal 批量扫描的调用方按它把规则映射回条目；无 provides
         * 的纯消费者规则没有 source-path 可作间接归属，这个字段是唯
         * 一可靠的映射键。填充来源见 parse_p1689（file 键优先，
         * primary-output 回显兜底）。
         */
        std::string file;
    };

    /**
     * @brief 一条清单记录（每个产出的 pcm）。
     *
     * @internal hash/mtime/size 是源的 stat 快路径与内容哈希；command 是
     * 规范生产 argv 的 sha256；pcm 是相对 engine_key 目录的文件名；
     * config 在 db 路线下是构建配置签名（自建路线为 ""）。
     */
    struct BmiEntry
    {
        std::string              name;      // 模块名（含分区拼写）
        std::string              source;    // 绝对接口源
        std::string              hash;      // 源字节的 sha256
        std::int64_t             mtime = 0; // 源 stat 快路径（file_clock 计数）
        std::int64_t             size = 0;
        std::string              command;        // 规范生产 argv 的 sha256
        std::vector<std::string> requires_names; // 直接 P1689 requires
        std::string              pcm;            // 相对 engine_key 目录的文件名
        /**
         * @brief 产出 pcm 的字节数（复用前校验；0 表示旧清单未记录）。
         *
         * @internal 旧清单没有该字段 → 0 → 保守重建（不迁移、不猜测）。
         * 尺寸校验挡住 0 字节与半截产物；sha256 可选且刻意不启用（每次
         * 复用读 30+ MB 会吃掉 hook 的 10s 预算）。
         */
        std::int64_t pcm_size = 0;
        bool         std_module = false; // std/std.compat 条目
        std::string  config;             // db 路线：构建配置签名（自建为 ""）
    };

    /**
     * @brief 缓存清单：增量运行判定复用所需的一切。
     *
     * @internal engine 是生产者的完整 clang_getClangVersion()；engine_key
     * 是写出时的缓存目录名；config_key 是规范生产者 flag 向量哈希。
     */
    struct BmiManifest
    {
        std::string           engine;
        std::string           engine_key;
        std::string           config_key;
        std::string           toolset_id;
        std::vector<BmiEntry> entries;
    };

    struct SelfBuildOptions
    {
        std::string root; // 项目根（扫描与合成命令的工作目录）
        /**
         * @brief ccg 配置目录（`<文件夹>`/`<配置>`/）：BMI 缓存子树与 clang-cl
         *        垫片的锚。
         *
         * @internal 缓存落
         * `<配置目录>`/bmi-self-`<平台>`/`<引擎键>`/`<配置键>`/；
         * 引擎无关共享的垫片落配置目录的父（布局文件夹根）。空值仅限无
         * CLI 语境的调用方：回退 `<root>`/.ccg/self/。
         */
        std::string ccg_config_dir;
        std::string std_value = "c++23"; // 整条链的语言轴
        bool        force = false;       // --force/--full：重建每个 pcm
        bool        dry_run = false;     // 仅计划：不生产、不写
        /**
         * @brief cl 方言路由：进来的编译命令以 cl 模式记录（msbuild 适配
         * 器发出的形状）。
         *
         * @internal 链随后切换到 clang-cl 方言（配方 A）：std.pcm 取自
         * MSVC 工具集自身的 modules/std.ixx，生产与扫描用 cl 拼写、消费
         * 者以 --driver-mode=cl 加钉住的 target 与 3 轴解析。生产者保持
         * 引擎自己的 clang、经命令内 --driver-mode=cl flag 驱动（版本锁
         * 仍成立——同一二进制）。
         */
        bool cl_mode = false;
        /**
         * @brief cl 命令记录的 include 目录（/I 与 -imsvc 值，已绝对）：
         * 构建实际编译所对的工具集事实——std 源发现键控于此。
         *
         * @internal 空值回落驱动器自身的报告。
         */
        std::vector<std::string> cl_include_dirs;
        /**
         * @brief 模块 TU 的 cl 命令记录的 /D 定义值。
         *
         * @internal 整形头的宏（如 UNICODE）骑在静默轴上；合成解析
         * 必须复现它们，否则项目头的解析与构建时不同。
         */
        std::vector<std::string> cl_defines;
        /**
         * @brief 构建编排自身解析出的 MSVC 工具集目录（msbuild 流水线
         * 的 cl 发现，`<toolset>`/bin/HostX/x/cl.exe）。
         *
         * @internal cl 适配器刻意从记录 argv 剥掉工具集根（clang-cl 自
         * 行配置它们），故 VCToolsVersion 钉住的构建只能经此提示显形——
         * 没有它，链会钉住最新安装的工具集、把 14.44 构建的 std.pcm 静
         * 默对着 14.51 头编译。
         */
        std::string msvc_toolset_hint;
        /**
         * @brief 编译数据库路线（clang/gcc 方言）：模块单元来自响应文件
         * 展开后不带模块投喂的编译数据库（多配置生成器记录每个配置的
         * 命令，而磁盘上只有已构建配置的 .modmap rsp 与 pcm）。
         *
         * @internal 权威规则：单元的 BMI 生产命令与消费者解析 argv 是它
         * 记录的 argv 加依赖闭包投喂加发接口增补——绝不是兜底 flag 向量
         * （那会产出与数据库所记录不同的程序配置的 BMI）。生产者二进制
         * 保持引擎自己的 clang（版本锁：跨版本 pcm 被拒 rc=4）。
         */
        bool db_mode = false;
        /**
         * @brief 逐模块单元文件的数据库记录命令（权威）。
         *
         * @internal 不在映射中的单元（cl 路由的单元、或记录缺席者）无权威
         * 可守、回落基线 argv。
         */
        cg::util::StringMap<CompileCommand> recorded;
        /**
         * @brief 本趟服务的构建配置签名（诊断用）。
         *
         * @internal 路由层按（配置，语言选项向量）组分趟运行；有记录向
         * 量时标签内嵌该组的向量。
         */
        std::string db_config_label;
        /**
         * @brief 本趟组的 PCM 语言选项轴（db 路线）。
         *
         * @internal 路由层按记录 argv 的白名单向量（pcm_langopt_vector）
         * 拆分每个构建配置的无投喂条目、逐组运行——每组拥有一个 std
         * pcm 变体，在同一 LangOpts 形状下生产与消费。跨组 import 以
         * 点名的 module-build-failed 行失败，而非静默混形状。全同向量
         * 的数据库坍缩为一组。兜底/cl 链上为空（彼处无记录权威）。
         */
        std::vector<std::string> langopt_axes;
        /**
         * @brief BMI 接口层内并行构建的期望工人数；0 = 自动按核。
         *
         * @internal 层内提交上限 = min(本值或自动值, 层宽)——层宽天然封顶
         * （一层 3 个接口绝不开 8 路）；层间屏障保证下游只喂上游已确定的
         * 传递闭包，语义与逐个串行构建完全一致。std/std.compat 伪节点保持
         * 分层循环之前的串行前置，不受本值影响。这是统一并发上限的第一
         * 段（第二段为 TU 解析池）；旗标与库配置的贯通接线住在 CLI 层。
         */
        int jobs = 0;
    };

    struct SelfBuildResult
    {
        /**
         * @brief 模块单元（接口与实现）的合成编译命令，拓扑序、投喂已
         * 附着；降级单元携带 preordained_failure + scan_imports 而非投喂。
         */
        std::vector<CompileCommand> commands;
        std::vector<std::string>    notes;        // 供 CLI 打印的 stderr 注记
        std::string                 cache_dir;    // bmi 引擎目录（诊断/测试）
        std::size_t                 built = 0;    // 本次产出的 pcm
        std::size_t                 reused = 0;   // 确认可复用的 pcm
        std::size_t                 purged = 0;   // 移除的条目（离开 DAG/配置）
        std::size_t                 degraded = 0; // 不会解析的 TU（tier-1）
    };

    namespace detail
    {

        /**
         * @brief 解析 libc++.modules.json / libstdc++.modules.json 文本。
         *
         * 模块条目取 "logical-name"（或 "name"）与 "source-path"（或
         * "source"），相对 base_dir 解析；可选的
         * local-arguments.system-include-directories 收集为布线。缺席或畸形
         * 时路径为空。
         */
        struct ModulesJson
        {
            std::string              std_path;
            std::string              compat_path;
            std::vector<std::string> wiring;
        };

        /**
         * @brief 清单快路径的 stat() 身份（与索引器新鲜度扫描同形状）。
         */
        struct BmiStat
        {
            bool         ok = false;
            std::int64_t mtime = 0;
            std::int64_t size = 0;
        };

        /**
         * @brief 源相对先前清单条目的新鲜度：先 stat 快路径，内容哈希作确认
         * 性决胜（pcm 字节与 mtime 永不是有效性；记录的源哈希才是）。
         *
         * @return 当前 stat 加有效哈希（快路径命中时用记录值免重读）；读不
         * 到时哈希为 ""。
         */
        struct SourceCheck
        {
            BmiStat     stat;
            std::string hash;
            bool        matches_prior = false; // 内容与条目一致
        };

        /**
         * @brief 记录 argv 的 MSVC 模块开关剥离结果（剥离层）。
         *
         * @internal argv 是剥除后的向量（没有任何开关被剥时与输入逐字节相
         * 同）；references 是 /reference 声明的模块名单——构建系统对该 TU
         * 消费哪些模块的声明，喂给注入时与扫描器结果取并集；stripped 标记
         * 是否剥除过任何 token（gnu 方言路线恒 false，重放零变化由此保证）。
         */
        struct MsvcModuleStrip
        {
            std::vector<std::string> argv;
            std::vector<std::string> references;
            bool                     stripped = false;
        };

        /**
         * @brief 一个 token 的 MSVC 模块开关归类。
         *
         * @internal none=不是模块开关；single=无值单 token；valued=带值开关
         * （值在下一 token 或冒号连写段内）。
         */
        enum class MsvcModuleSwitchKind
        {
            none,
            single,
            valued
        };

        /**
         * @brief msvc_module_switch_classify 的归类结果。
         *
         * @internal kind 为 none 时其余字段无意义；canonical 是命中的规范
         * 拼写（无前缀无值形态，指向共享清单的静态存储），供消费方区分具体
         * 旗标（如 /reference 记账）；joined 为真表示冒号连写形态
         * （"X:value"，值段在 joined_value），此时值已随 token 整体剥除，
         * 消费方绝不能再吞下一 token。
         */
        struct MsvcSwitchMatch
        {
            MsvcModuleSwitchKind kind = MsvcModuleSwitchKind::none;
            std::string_view     canonical;
            std::string_view     joined_value;
            bool                 joined = false;
        };

        /**
         * @brief 模块单元文本强制包含的剥离结果（相邻发现配套项）。
         *
         * @internal argv 是剥除后的向量（没有命中时与输入逐字节相同）；
         * removed 记名被剥除的强制包含路径（值缺席的裸旗标剥 token 不记
         * 名），供逐文件诊断使用。
         */
        struct ForcedIncludeStrip
        {
            std::vector<std::string> argv;
            std::vector<std::string> removed;
        };

        /**
         * @brief 单趟 clang-scan-deps P1689 扫描：编译数据库 json 落临时
         *        文件、run_tool 发射、解析规则集。
         *
         * @internal self_build_modules 的 scan_batch 与纯头单元语料的
         *           classic 降级通道共用同一发射形状（argv0 + 逐文件
         *           旗标 + 文件清单），差异只在调用方组装的旗标向量；
         *           抽出共享体使两处发射逐字节同源。每条命令追加
         *           -o <输入路径>：P1689 输出不携带翻译单元的 file 键，
         *           扫描器把命令的输出名原样回显为 primary-output，
         *           注入输入路径即让回显携带归属，解析层据此填
         *           ScanRule.file，批量发射的调用方按它把规则映射回
         *           条目。输出名在 P1689 伪预处理中不落盘，仅作回显。
         *
         * @param root           编译数据库的 directory 字段（工作目录）。
         * @param argv0          扫描命令首 token（驱动器或垫片）。
         * @param scan_deps      clang-scan-deps 可执行路径。
         * @param files          待扫描文件（绝对路径）。
         * @param module_units_batch  true 时追加 -x c++-module（模块单元批）。
         * @param flags_per_file 与 files 对齐的扫描旗标（每文件一份）。
         * @return 规则集与扫描器 stderr 首行（spawn 失败时为固定文案）。
         */
        struct P1689Scan
        {
            std::vector<ScanRule> rules; ///< 解析出的规则（失败时为空）
            std::string err; ///< 扫描器输出首行（拼接先例：err 优先，out 兜底）
        };

        /**
         * @brief 一个 DAG 节点（项目接口、分区、或 std 伪节点）。
         *
         * @internal direct 是直接 requires（已解析名）。拓扑走查后的解析
         * 状态：reusable = 磁盘有 pcm 且键匹配、无需重建；available = 已构建
         * 或可复用；pcm 是绝对路径（不可用时为 ""）；failure 是不可用时的
         * 点名类文本。std 伪节点的 source 为 ""。
         */
        struct BmiNode
        {
            std::string              name;
            std::string              source{};
            bool                     interface = true;
            std::vector<std::string> direct{};
            bool        reusable = false;  // 磁盘有 pcm + 键匹配，无需重建
            bool        available = false; // 已构建或可复用
            std::string pcm{};             // 绝对 pcm 路径（不可用时为 ""）
            std::string failure{};         // 不可用时的点名类文本
        };

        /** @brief 跨配置捐赠命中：donor 的绝对 pcm 路径与清单记录尺寸。 */
        struct DonorPcm
        {
            std::string  path;
            std::int64_t size = 0;
        };

        /**
         * @brief std 系模块构建的只读输入面。
         *
         * @internal opt 供 force 门、std 值与配置标签；driver 是引擎 clang
         * 可执行；std_source 是标准库实现的 std 源发现结果；config_dir 是
         * pcm 落点目录；shared_ccg_root/engine_key/engine_version 供跨配
         * 置捐赠定位兄弟配置目录；cl_std/dialect_cl/langopt_axes 决定
         * argv 的方言形态；prior 是上一轮清单条目表（复用判定的命中面）。
         */
        struct StdBuildCtx
        {
            const SelfBuildOptions&              opt;
            const StdModuleSource&               std_source;
            const std::string&                   driver;
            const std::string&                   config_dir;
            const std::string&                   engine_dir;
            const std::string&                   shared_ccg_root;
            const std::string&                   engine_key;
            const std::string&                   engine_version;
            const std::string&                   cl_std;
            const std::vector<std::string>&      langopt_axes;
            const cg::util::StringMap<BmiEntry>& prior;
            bool                                 dialect_cl = false;
        };

        /**
         * @brief std 系模块构建的可变输出面。
         *
         * @internal manifest 登记成功条目（复用、捐赠、编译三个出口各一
         * 条）；out 累加 reused/built 计数；std_error 只在编译失败路径整
         * 体赋值——后一次构建的失败会覆盖前一次的细节。
         */
        struct StdBuildIo
        {
            BmiManifest&     manifest;
            SelfBuildResult& out;
            std::string      std_error; // 失败构建的细节
        };

        /**
         * @brief 自建扫描的方言与旗标基座（规划期决策面的只读快照）。
         */
        struct ScanFlagsBase
        {
            bool        db = false; ///< 编译数据库路线（记录 argv 是旗标权威）
            bool        cl = false; ///< cl 方言
            std::string root;       ///< 工程根（扫描发射的 directory）
            std::string std_value;  ///< gnu 方言 -std 拼写
            std::vector<std::string> langopt_axes; ///< 附加语言选项轴
            std::vector<std::string> gnu_base; ///< gnu 基座 argv（含 -I root）
            std::vector<std::string> cl_base;  ///< cl 基座 argv（含 -imsvc /D）
        };

        /** @brief 层前预备（主线程纯读组装，构建任务的输入）。 */
        struct LayerPrep
        {
            std::string              name;
            std::vector<std::string> argv;    // 组装产物（未含源与输出参数）
            std::string              command; // 规范生产命令哈希
            const BmiEntry*          prior_entry = nullptr; // 清单命中（可空）
            std::string              pcm;                   // 绝对产物路径
        };

        /** @brief 层内一个构建任务的结果槽（任务按下标独占写）。 */
        struct LayerOutcome
        {
            std::optional<BmiEntry> entry;   // 构建成功（产物已原子替换落盘）
            std::string             failure; // 失败文本（含异常收编形态）
        };

        /**
         * @brief 自建流水线的引擎事实：装载引擎的 clang 版本串与
         * clang-scan-deps 的路径。
         *
         * @internal 由前置校验产出，扫描段与缓存段按常量引用读取。
         */
        struct SelfBuildEngine
        {
            std::string version;
            std::string scan_deps;
        };

    } // namespace detail
} // namespace cg::clang
