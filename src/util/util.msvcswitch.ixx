/**
 * @module cg.util.msvcswitch
 *
 * @brief MSVC 模块开关规范拼写、cl 参数中的路径判定与分写开关的值判定。
 *
 * @internal
 * 消费方全部经本清单取名单、绝不自带副本：cg.msbuild.translate 的分值
 * 开关投影（cdb 忠实成对保留）、cg.clang.bmi 的剥离层与归类判定（喂
 * clang 家工具前成对剥除）、cg.clang.pch 的影子重放剥离分支。分写开关
 * 后面是不是值（value_follows）全仓只在本模块判，消费方不再各自按平台
 * 或按"旧行为"分支。
 * 拼写按 MSBuild 规范记录（无 '/' 前缀、无值段）；各消费方按自己的方言
 * 惯例做前缀与大小写适配。暂基准 = 剥离层的历史六项全集；若后续上游
 * 审计产出机读清单，以对表校正为准。clang 家工具对 /ifcOutput 族无
 * 对应实现（产物位置由 DAG 节点与闭包注入决定），故这些开关只在 cdb
 * 里忠实记录、绝不进入引擎 argv。
 */
export module cg.util.msvcswitch;

import std;
import cg.util.platform.environment;
import cg.util.sourcefile;

export namespace cg::util::msvcswitch
{

    /**
     * @brief 带值模块开关（两段式 "X 值" 与冒号连写 "X:value" 都算）。
     *
     * @internal ifcOutput/scanDependencies/sourceDependencies 是 .ixx 双趟
     * 命令的实发开关；ifcSearchDir/reference 是消费 TU 的搜索与名单开关；
     * exportHeader 是头文件单元产物开关（语料未实发不影响入表——清单对齐
     * 全集，语料实证不是入表的必要条件）。
     */
    inline constexpr std::string_view valued[] = {
        "ifcOutput",
        "scanDependencies",
        "sourceDependencies",
        "exportHeader",
        "ifcSearchDir",
        "reference"};

    /** @brief 无值单 token 模块开关（TU 性质标记，无值段可吞）。 */
    inline constexpr std::string_view single[] = {
        "interface",
        "internalPartition"};

    /// cl 的普通带值选项按规范大小写匹配。模块选项仍使用上面的专用清单。
    enum class Kind
    {
        Unknown,
        Include,
        ExternalInclude,
        ForceInclude,
        Define,
        Undefine,
        Keep,
        Output,
        PchFile,
        CreatePch,
        UsePch,
        Dump,
        Other
    };

    struct Option
    {
        std::string_view name;
        Kind             kind = Kind::Unknown;
        bool             joined = true; // 允许前缀后直接连写值

        constexpr auto include() const -> bool
        {
            return kind == Kind::Include || kind == Kind::ExternalInclude
                   || kind == Kind::ForceInclude;
        }

        constexpr auto output() const -> bool
        {
            return kind == Kind::Output || kind == Kind::PchFile;
        }

        constexpr auto pch_header() const -> bool
        {
            return kind == Kind::CreatePch || kind == Kind::UsePch;
        }

        constexpr auto pch() const -> bool
        {
            return pch_header() || kind == Kind::PchFile;
        }

        constexpr auto required() const -> bool
        {
            return include() || kind == Kind::Define || kind == Kind::Undefine
                   || kind == Kind::Keep;
        }
    };

    inline constexpr Option options[] = {
        {"/I", Kind::Include},
        {"/external:I", Kind::ExternalInclude},
        {"/FI", Kind::ForceInclude},
        {"/D", Kind::Define},
        {"/U", Kind::Undefine},
        {"/FU", Kind::Keep},
        {"/AI", Kind::Keep},
        {"/arch", Kind::Keep, false},
        {"/source-charset", Kind::Keep, false},
        {"/execution-charset", Kind::Keep, false},
        {"/validate-charset", Kind::Keep, false},
        {"/Fo", Kind::Output},
        {"/Fd", Kind::Output},
        {"/Fp", Kind::PchFile},
        {"/Yc", Kind::CreatePch},
        {"/Yu", Kind::UsePch},
        {"/Fi", Kind::Dump},
        {"/Fa", Kind::Dump},
        {"/Fe", Kind::Dump},
        {"/Fm", Kind::Dump},
        {"/FR", Kind::Other},
        {"/Tc", Kind::Other},
        {"/Tp", Kind::Other}};

    /// POSIX 上区分 /Fo/tmp/a.obj、/Foobj/a.obj 和 /Forms/x.h。首段
    /// 只碰巧以输出前缀开头时，要求后缀或目录分隔符能证明是连写产物。
    [[nodiscard]]
    inline auto match(std::string_view token) -> Option
    {
        if (!token.starts_with('/'))
        {
            return {};
        }
        for (const auto& option : options)
        {
            if (token == option.name)
            {
                return option;
            }
            if (!option.joined || !token.starts_with(option.name))
            {
                continue;
            }
            if constexpr (!platform::is_windows)
            {
                const auto value = token.substr(option.name.size());
                const auto slash = value.find('/');
                if (slash != std::string_view::npos && slash != 0
                    && value.substr(0, slash).find_first_of(":=\\\"")
                           == std::string_view::npos)
                {
                    // 宏名没有路径分隔符。/Users/... 不是 /U，/DROOT=/tmp
                    // 则在上面由等号识别。
                    if (option.kind == Kind::Define
                        || option.kind == Kind::Undefine)
                    {
                        return {};
                    }
                    if (option.output() && !value.ends_with('/')
                        && !value.ends_with(".obj") && !value.ends_with(".o")
                        && !value.ends_with(".pch") && !value.ends_with(".pdb"))
                    {
                        return {};
                    }
                }
            }
            return option;
        }
        return {};
    }

    /// 只有 /usr 这样的单段 POSIX 路径需要询问文件系统。多段路径
    /// 可能尚未生成，不能依赖目录是否已创建。
    [[nodiscard]]
    inline auto is_option(std::string_view token) -> bool
    {
        if (!token.starts_with('/'))
        {
            return token.starts_with('-');
        }
        namespace fs = std::filesystem;
        if constexpr (!platform::is_windows)
        {
            if (token == "/")
            {
                return false;
            }
            const auto slash = token.find('/', 1);
            const auto head = token.substr(0, slash);
            if (head.find_first_of(":=") != std::string_view::npos
                || match(token).kind != Kind::Unknown)
            {
                return true;
            }
            if (slash != std::string_view::npos)
            {
                return false;
            }
            std::error_code ec;
            return token.size() == 2 || !fs::exists(fs::path{token}, ec);
        }
        else
        {
            return true;
        }
    }

    /**
     * @brief 分写的 cl 参数如何解释下一个记号。
     * Windows 采集保留必填参数的原始配对。重放编译数据库时还要考虑
     * 手写命令漏值的情况，不能吞掉下一开关。两者都允许 /FI 指向 .cpp。
     * /Fo、/Fd、/Fp 等产物与预编译头选项用同一规则：不能把源文件
     * 当作值，否则采集会少记一个输入，重放也会误删它。
     */
    enum class ValueRule
    {
        Replay,
        Required,
        Output
    };

    /// @brief 分写开关 argv[i] 后面是不是它的值；规则见 ValueRule。
    [[nodiscard]]
    inline auto value_follows(
        std::span<const std::string> argv,
        std::size_t                  i,
        ValueRule                    rule) -> bool
    {
        if (i >= argv.size() || i + 1 == argv.size())
        {
            return false;
        }
        if (platform::is_windows && rule == ValueRule::Required)
        {
            return true;
        }
        const auto& next = argv[i + 1];
        return !is_option(next)
               && (rule != ValueRule::Output || !is_tu_input_file(next));
    }

    [[nodiscard]]
    inline auto cl_value_follows(
        std::span<const std::string> argv,
        std::size_t                  i) -> bool
    {
        return value_follows(argv, i, ValueRule::Replay);
    }

    /// 必填值的分写判定（Windows 采集按原命令成对保留）。
    [[nodiscard]]
    inline auto required_value_follows(
        std::span<const std::string> argv,
        std::size_t                  i) -> bool
    {
        return value_follows(argv, i, ValueRule::Required);
    }

    /// 可缺值的分写判定：/Fo /Fd /Fp /Yc /Yu 等产物与头名。clang 侧的
    /// 模块开关剥离经 cg.clang.detail 的同名转发使用它。
    [[nodiscard]]
    inline auto cl_header_value_follows(
        std::span<const std::string> argv,
        std::size_t                  i) -> bool
    {
        return value_follows(argv, i, ValueRule::Output);
    }

} // namespace cg::util::msvcswitch
