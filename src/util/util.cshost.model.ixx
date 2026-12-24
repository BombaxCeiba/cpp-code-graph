/**
 * @module cg.util.cshost.model
 *
 * @brief 对象协议的六个类型（错误码、协议面、对象类、实参、结果、路由）与两个字
 *        节判定函数（命令词成分字节、ASCII 小写折叠）。纯类型，不含宿主逻辑。
 */
export module cg.util.cshost.model;

import std;

export namespace cg::util::cshost
{

    /**
     * @brief 对象协议错误码（与垫片侧 ObjectHost 逐值对齐；负数专用，
     *        0 成功、正数为句柄 token）。
     *
     * -1..-20 是垫片回传的协议码；-30 起是宿主侧补充（线不可用、命令
     * 超出通道档位），与垫片码区间隔离便于归因。
     */
    enum class ObjErr : std::int32_t
    {
        Ok = 0,                ///< 成功
        Channel = -1,          ///< 共享内存/结构体通道异常
        Payload = -2,          ///< 命令载荷非法（坏 JSON/形参缺失/长度越界）
        UnknownClass = -3,     ///< ObjCreate 类名未知
        Construct = -4,        ///< 静态工厂构造异常（诊断文本随通道回传）
        TableFull = -5,        ///< 垫片句柄表满
        Abi = -6,              ///< 结构体桥 ABI 不匹配（尺寸/版本判据）
        BadHandle = -10,       ///< 句柄值形态非法（非数字/越界）
        StaleHandle = -11,     ///< 句柄已失效（拆除后或从未存在的 token）
        UnknownMethod = -12,   ///< 方法名未知或签名不符协议
        MethodFailure = -13,   ///< 实例方法执行异常（诊断文本随通道回传）
        Overflow = -14,        ///< 结果超出该句柄级的通道视图容量
        NotOnLine = -20,       ///< 类不被本线承载（7 线请求 MsbuildEval）
        LineUnavailable = -30, ///< 宿主侧：目标线的引擎不可用
        CmdTooLarge = -31,     ///< 宿主侧：命令载荷超出通道档位容量
    };

    /** @brief 协议面（宿主内两面各自独立记账与择线）。 */
    enum class Face : std::uint8_t
    {
        SelectString, ///< Select-String 服务面（四候选降级链择线）
        Evaluation,   ///< MSBuild 求值面（钉 51 线）
    };

    /** @brief 垫片侧可构造的对象类（决定通道视图档位与线承载面）。 */
    enum class ObjClass : std::uint8_t
    {
        SelectStringCore, ///< 结构化查找意图提取（51/7 两线都承载）
        MsbuildEval,      ///< MSBuild 工程求值会话（仅 51 线承载）
    };

    /** @brief ObjCall 的命名实参（键 = 垫片侧方法形参名，值 = 字符串）。 */
    struct ObjArg
    {
        std::string_view name;
        std::string_view value;
    };

    /**
     * @brief 一次通道调用的结果。
     *
     * rc 为 0 时 payload 是方法返回 JSON；rc 为负错误码时 payload 是
     * 诊断文本（只取证不解析）。
     */
    struct ObjOutcome
    {
        std::int32_t rc{static_cast<std::int32_t>(ObjErr::Ok)};
        std::string  payload{};

        /** @brief 是否成功。 */
        [[nodiscard]]
        auto ok() const noexcept -> bool
        {
            return rc == 0;
        }
    };

    /** @brief 引擎路由（降级链的最终落点，含四候选细分）。 */
    enum class Route : std::uint8_t
    {
        None = 0,          ///< 全链失败（快速否决）
        Clr51,             ///< 5.1 主路径：mscoree + CLR 4.0 + GAC 引擎
        HostfxrInstall,    ///< 候选一：装机版 dotnet 的 hostfxr + pwsh 目录
        HostfxrStandalone, ///< 候选二：DOTNET_ROOT 独立 dotnet
        HostfxrStoreCopy,  ///< 候选三：商店版 pwsh 复制布局（自刷新缓存）
    };

    /// 命令名词边界的成分字节：ASCII 字母、数字、下划线、连字符。
    /// PowerShell 命令名词与 shell 命令词的边界判定共用此集。
    [[nodiscard]]
    constexpr auto is_command_word_byte(char c) -> bool
    {
        const unsigned char u = static_cast<unsigned char>(c);
        return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z')
               || (u >= '0' && u <= '9') || u == '_' || u == '-';
    }

    /// ASCII 大写折叠为小写（其余字节原样；UTF-8 多字节序列不含
    /// ASCII 字母字节，字节级折叠安全）。本模块无法导入 cg.util 核心
    /// （核心再导出本模块，反向导入成环），字节级折叠的单点在此。
    [[nodiscard]]
    constexpr auto ascii_lower_byte(char c) -> char
    {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    }

} // namespace cg::util::cshost
