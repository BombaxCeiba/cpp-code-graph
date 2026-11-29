module;
// <cstdlib> 无条件引入：读环境变量在微软编译器下走 _dupenv_s，写环境变量
// 在 Windows 上一律走 _putenv_s，两者都是运行库的扩展名，不随 import std
// 的 std 模块可达（实测 MSVC 14.51：C3861 找不到标识符；clang 配微软运行
// 库时同样不保证）；其余平台的 setenv / unsetenv 由系统头文件声明，也不在
// std 模块里。<ctime> 只为微软编译器的 gmtime_s，一并无条件引入，省得两段
// 条件各管一个头。
#include <cstdlib>
#include <ctime>

/**
 * @module cg.util.cstd
 *
 * @brief C 标准库平台差异的唯一封装点：get_env / set_env / unset_env /
 *        ScopedEnv / gmtime_utc / iso8601_utc_timestamp / epoch_ms。MSVC 把
 *        getenv / gmtime 家族标记为 C4996 弃用（仅提示，行为不变），其余
 *        工具链无此标记。调用方一律经由本模块，不再直接触碰 std::getenv /
 *        std::gmtime / _putenv_s / setenv。
 *
 * @internal
 * 微软侧走安全变体：_dupenv_s（把值拷进运行库堆上的自有缓冲，缓冲由
 * 带删除器的拥有型指针持有、随作用域交还）与 gmtime_s；非微软侧保留
 * std::getenv / std::gmtime 原样（无弃用告警）。语义统一为值返回：
 * get_env 用 optional 区分“未设置”与“空串”；gmtime_utc 返回 std::tm
 * 值，调用方不再持有指向运行库静态缓冲的指针。实测（MSVC 14.51）这
 * 两个扩展名不随 import std 可达（C3861），故微软分支在全局模块片段
 * 回退 include（见文件头）。删除器取自 cg.util.handle（同为封装单元）。
 * 与 cg.util.platform 的分工：那边是操作系统探针，这边是 C 运行库差异。
 * 写环境变量只有一处生产用途：启动器派工作进程前改两个预算变量、派生后改
 * 回，所以配了一个按作用域恢复的守卫 ScopedEnv。Windows 上写走 _putenv_s
 * （运行库内部同步进程环境块，子进程继承到的就是新值；空值等于删除），其余
 * 平台走 setenv / unsetenv。读现有站点全部是启动期一次性读取，无线程顾虑。
 */
export module cg.util.cstd;

import std;
import cg.util.handle;

export namespace cg::util::cstd
{

    /**
     * @brief 读环境变量；未设置返回空 optional（与设置为空串区分）。
     */
    [[nodiscard]]
    inline auto get_env(const char* name) -> std::optional<std::string>
    {
#ifdef _MSC_VER
        std::size_t len = 0;
        // 缓冲直接由拥有者接住：下面拷贝成字符串若抛出，缓冲也随作用域
        // 交还。
        handle::OwnedPtr<char, handle::HeapDeleter> buffer;
        _dupenv_s(&buffer, &len, name);
        if (!buffer)
        {
            return std::nullopt;
        }
        return std::string{buffer.get()};
#else
        const char* raw = std::getenv(name);
        if (raw == nullptr)
        {
            return std::nullopt;
        }
        return std::string{raw};
#endif
    }

    /**
     * @brief 写环境变量，返回是否成功。
     *
     * @internal
     * Windows 走 _putenv_s：运行库会同步进程环境块，之后派生的子进程继承
     * 到的就是新值。值按 UTF-8 原样写入。
     */
    inline auto set_env(const char* name, std::string_view value) -> bool
    {
#ifdef _WIN32
        return _putenv_s(name, std::string{value}.c_str()) == 0;
#else
        return ::setenv(name, std::string{value}.c_str(), 1) == 0;
#endif
    }

    /**
     * @brief 删掉一个环境变量，返回是否成功。
     *
     * @internal
     * Windows 走 _putenv_s 传空值：运行库把空值当作删除，get_env 随后读
     * 回"未设置"。
     */
    inline auto unset_env(const char* name) -> bool
    {
#ifdef _WIN32
        return _putenv_s(name, "") == 0;
#else
        return ::unsetenv(name) == 0;
#endif
    }

    /**
     * @brief 按作用域改环境变量的守卫：构造时记下原值（含"未设置"）并写
     *        入新值，析构时恢复。
     *
     * @internal
     * 启动器派工作进程前把总预算与预留改成工作进程的取值，派生并等完之后
     * 必须改回本进程自己的取值（后面算截止余量还要用）：守卫保证中途返回
     * 或异常都恢复。只能移动；被移动走的对象不再恢复任何东西。
     */
    class ScopedEnv
    {
    public:
        /** @brief 记下 name 的当前值，再写入 value。 */
        ScopedEnv(const char* name, std::string_view value) : name_{name}
        {
            saved_ = get_env(name);
            static_cast<void>(set_env(name, value));
            active_ = true;
        }

        ScopedEnv(const ScopedEnv&) = delete;
        auto operator=(const ScopedEnv&) -> ScopedEnv& = delete;

        ScopedEnv(ScopedEnv&& other) noexcept
            : name_{std::move(other.name_)}, saved_{std::move(other.saved_)},
              active_{std::exchange(other.active_, false)}
        {
        }

        auto operator=(ScopedEnv&& other) noexcept -> ScopedEnv&
        {
            if (this != &other)
            {
                restore_();
                name_ = std::move(other.name_);
                saved_ = std::move(other.saved_);
                active_ = std::exchange(other.active_, false);
            }
            return *this;
        }

        ~ScopedEnv() { restore_(); }

    private:
        /** @brief 恢复原值；没改过（或已经恢复过）就什么都不做。 */
        auto restore_() noexcept -> void
        {
            if (!active_)
            {
                return;
            }
            active_ = false;
            if (saved_.has_value())
            {
                static_cast<void>(set_env(name_.c_str(), *saved_));
            }
            else
            {
                static_cast<void>(unset_env(name_.c_str()));
            }
        }

        std::string                name_;
        std::optional<std::string> saved_;
        bool                       active_ = false;
    };

    /**
     * @brief UTC 日历换算（值返回）。输入来自系统时钟恒有效；零初始化
     *        保证任何失败路径下也没有未定义读。
     */
    [[nodiscard]]
    inline auto gmtime_utc(std::time_t moment) -> std::tm
    {
        std::tm parts{};
#ifdef _MSC_VER
        gmtime_s(&parts, &moment);
#else
        parts = *std::gmtime(&moment);
#endif
        return parts;
    }

    /**
     * @brief 当前 UTC 时间戳，"YYYY-MM-DDTHH:MM:SSZ"。
     *
     * MSBuild 注册表的溯源时间戳与 capture 表的行时间戳同形状（本函数
     * 是两者的唯一来源，收敛昔日两份逐字相同的本地实现）；std::format
     * 没有 tm 特化，封装在此而非调用方手拼 tm 字段。
     */
    [[nodiscard]]
    inline auto iso8601_utc_timestamp() -> std::string
    {
        const std::time_t now = std::chrono::system_clock::to_time_t(
            std::chrono::system_clock::now());
        const std::tm parts = gmtime_utc(now);
        return std::format(
            "{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z",
            parts.tm_year + 1900,
            parts.tm_mon + 1,
            parts.tm_mday,
            parts.tm_hour,
            parts.tm_min,
            parts.tm_sec);
    }

    /**
     * @brief 当前 Unix 纪元毫秒（system_clock 口径）。
     *
     * 失败退避、租约算术、审计时间戳与诊断打点共用同一时钟口径——
     * 昔日各模块各写一份同形表达式，收敛于此单点；毫秒精度与
     * std::int64_t 返回和被收敛的各本地副本逐字一致。
     */
    [[nodiscard]]
    inline auto epoch_ms() -> std::int64_t
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

} // namespace cg::util::cstd
