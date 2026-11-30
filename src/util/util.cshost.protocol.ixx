/**
 * @module cg.util.cshost.protocol
 *
 * @brief 对象协议面：引用计数句柄 CsRef、开门函数、便捷入口、诊断入口与协议测试
 *        面。Windows 上三个原语经择线与通道两个单元落地；其他平台全部入口返回不
 *        可用。
 */
export module cg.util.cshost.protocol;

import std;
import cg.util.platform;
import cg.util.cshost.model;
import cg.util.cshost.engine;
import cg.util.cshost.chain;
import cg.util.cshost.channel;

export namespace cg::util::cshost
{

    /**
     * @brief 经进程内引擎解析一段 PowerShell 命令文本。
     *
     * Select-String 服务面的便捷入口：内部开一个 SelectStringCore
     * 短会话（ObjCreate → ObjCall("Extract") → 引用计数归零拆除），
     * 通道成本与历史单函数协议同为共享内存往返级。
     *
     * @param ps_script_utf8 完整命令文本（UTF-8）。
     * @return shim 产出的结构化查找请求 JSON 文本；预筛未命中、引擎
     *         不可用或通道失败时返回 std::nullopt（调用方按空手处理）。
     *
     * 加载前预筛在引擎初始化之前完成（微秒级字节扫描），未提及
     * Select-String/sls 的命令不付任何引擎成本。
     */
    [[nodiscard]]
    auto parse_via_engine(std::string_view ps_script_utf8)
        -> std::optional<std::string>;

    /** @brief 最近一次 Select-String 面实际使用的路由（诊断与测试）。 */
    [[nodiscard]]
    auto last_route() -> Route;

    /** @brief Select-String 面降级链的过程诊断（每候选一行结论，分号连接）。 */
    [[nodiscard]]
    auto last_detail() -> std::string_view;

    /**
     * @brief 指定面的过程诊断（求值面装载失败经此取指引性文本）。
     *
     * @param face 目标面（Select-String 面等价 last_detail）。
     */
    [[nodiscard]]
    auto face_detail(Face face) -> std::string_view;

    /**
     * @brief 降级链状态复位（仅测试钩子）。
     *
     * 配合 CCG_PSHOST_FORBID 注入重走降级链；已加载的引擎句柄刻意不
     * 卸载（CLR 不可卸载、hostfxr 委托生命周期属进程级），复位只清除
     * "已解析"记账令下一次调用重走候选序列。产品代码不得调用。
     */
    void reset_for_tests();

} // namespace cg::util::cshost

namespace cg::util::cshost
{
    /**
     * 句柄盒：C++ 侧引用计数的宿主载体（模块内部类型，导出面只见
     * CsRef）。refs 为 0/1 闸的计数器；stale 是看门狗短路闩——置位后
     * 归零析构不再触发 ObjDestroy（垫片孤儿线程仍在使用对象）。
     */
    struct HandleBox
    {
        Face                       face{};
        ObjClass                   cls{};   // 决定 51 线通道视图档位
        std::int32_t               token{}; // 垫片侧句柄（正数）
        std::atomic<std::uint32_t> refs{1};
        std::atomic<bool>          stale{false};
    };

    /** 引用计数归零的收尾（Windows 侧拆除句柄并释放盒子；POSIX 只删盒子）。 */
    void drop_handle_last(HandleBox* box);

    namespace detail
    {

        /**
         * @name 对象协议三件的本体。
         *
         * @internal
         * 本单元内部（CsRef、开门函数、归零拆除）走的实现函数，不导出；
         * 定义在各平台分支里。对外只导出协议测试面 protocol_test 里的三
         * 个转发，那里写明了它的用途。
         */
        /** @{ */
        [[nodiscard]]
        auto create_object(
            Face              face,
            ObjClass          cls,
            std::wstring_view assembly_dir) -> std::int32_t;
        [[nodiscard]]
        auto call_object(
            Face                    face,
            ObjClass                cls,
            std::int32_t            token,
            std::string_view        method,
            std::span<const ObjArg> args) -> ObjOutcome;
        [[nodiscard]]
        auto destroy_object(Face face, std::int32_t token) -> std::int32_t;
        /** @} */

    } // namespace detail
}

export namespace cg::util::cshost
{

    /**
     * @brief 对象句柄的 RAII 值类型（计数参与权：拷贝 = AddRef、
     *        析构 = Release，归零析构触发垫片拆除三件套）。
     *
     * 语义纪律：Release 归零后句柄已死，继续持有或复活同号句柄是
     * 错误用法（COM/DAS 同款"归零即失效"）；看门狗超时会话先
     * abandon() 再放手——归零只弃计数、不拆除（垫片孤儿线程仍在
     * 使用对象）。abandon 后 call 一律拒绝（会话已放弃）。
     *
     * 多对象并存各自独立计数互不串扰（如 --all 多配置循环每配置
     * 一个 MsbuildEval 会话 = 各一个 CsRef，结束各自归零各自拆）。
     */
    class CsRef
    {
    public:
        /** @brief 空句柄（不持有任何对象）。 */
        CsRef() = default;

        CsRef(const CsRef& other) noexcept;
        CsRef(CsRef&& other) noexcept;
        CsRef& operator=(const CsRef& other) noexcept;
        CsRef& operator=(CsRef&& other) noexcept;
        ~CsRef();

        /** @brief 是否持有活句柄。 */
        [[nodiscard]]
        auto valid() const noexcept -> bool;

        /** @brief 所属协议面。 */
        [[nodiscard]]
        auto face() const noexcept -> Face;

        /** @brief 对象类。 */
        [[nodiscard]]
        auto obj_class() const noexcept -> ObjClass;

        /** @brief 垫片侧句柄 token（诊断与协议测试）。 */
        [[nodiscard]]
        auto token() const noexcept -> std::int32_t;

        /**
         * @brief 看门狗短路：标记放弃（stale 闩）。
         *
         * 此后 call 一律拒绝；析构归零只弃计数、不调 ObjDestroy——
         * 垫片孤儿线程仍在使用对象，此刻拆除等于对托管对象的
         * use-after-free，对象与孤儿线程一起活到进程退出。放弃是
         * 会话级单向动作，作用于整个句柄盒。
         */
        void abandon() noexcept;

        /**
         * @brief 经句柄调用实例方法（ObjCall 的 RAII 面）。
         *
         * @param method 垫片侧公有实例方法名（全 string 形参、string
         *               返回的协议方法）。
         * @param args   命名实参表。
         * @return 成功时 payload 为方法返回 JSON；失败时 rc 携带专用
         *         错误码、payload 为诊断文本。
         */
        [[nodiscard]]
        auto call(std::string_view method, std::span<const ObjArg> args) const
            -> ObjOutcome;

    private:
        friend struct CsRefFactory;

        explicit CsRef(HandleBox* box) noexcept : box_{box} {}

        HandleBox* box_ = nullptr;
    };

    /**
     * @brief 开一个 SelectStringCore 会话（四候选降级链择线）。
     *
     * @return 可用引擎时返回计数 1 的句柄；全链失败返回 std::nullopt
     *         （诊断经 face_detail(Face::SelectString)）。
     */
    [[nodiscard]]
    auto open_select_string() -> std::optional<CsRef>;

    /**
     * @brief 开一个 MsbuildEval 求值会话，失败时带回错误码，而不是只
     *        返回空。
     *
     * 求值面钉 51 线，不走降级链：VS 自带 Microsoft.Build.dll 是 net472
     * 程序集，CoreCLR（7 线）装不下 .NET Framework 家族程序集，求值面
     * 只由 51 线承载；51 线不可用（垫片缺席 / CLR 起不来）= 调用方按
     * 指引性报错处理。
     *
     * @internal
     * 失败时带回的就是对象协议错误码（负数）：51 线不可用时是
     * LineUnavailable，构造失败（目录无效 / 引擎程序集缺失）时是垫片
     * 回传的 ErrConstruct。求值客户端凭错误码决定重试与诊断，不必绕过
     * 封装类去调裸原语探一下。
     *
     * @param assembly_dir MSBuild.exe 同目录（VS 自带程序集的解析根，
     *                     经 ObjCreate 构造参数递入；垫片的依赖解析
     *                     只认这个根）。
     * @return 成功时是计数 1 的会话句柄；失败时是对象协议错误码。
     */
    [[nodiscard]]
    auto try_open_msbuild_eval(std::wstring_view assembly_dir)
        -> std::expected<CsRef, std::int32_t>;

} // namespace cg::util::cshost

/**
 * @brief 对象协议底层通道原语的协议测试面：直接以裸 token 驱动三件。
 *
 * 只供对象协议测试使用。那里的被测对象就是原语本身（陈旧句柄的对抗
 * 验证要绕过引用计数），别的代码不得导入本命名空间：生产路径一律走
 * CsRef（开门函数 + call），防泄漏防复活；本单元内部经不导出的实现函
 * 数。模块机制下不导出的名字对导入方不可见，测试要直调就只能导出，
 * 所以三个原语在这个单独的命名空间里导出，名字一望即知用途，不再与
 * 开门函数同处一个导出面。
 */
export namespace cg::util::cshost::protocol_test
{

    /**
     * @brief ObjCreate 通道原语。
     *
     * @return token（正数）或负错误码。
     */
    [[nodiscard]]
    auto obj_create(Face face, ObjClass cls, std::wstring_view assembly_dir)
        -> std::int32_t
    {
        return detail::create_object(face, cls, assembly_dir);
    }

    /**
     * @brief ObjCall 通道原语：按句柄与方法名反射分派实例方法。
     *
     * @param cls  句柄类（51 线据此选通道视图档位：SelectStringCore
     *             小档 64KB、MsbuildEval 大档 4MB）。
     * @param token 垫片侧句柄。
     * @return 成功时 payload 为方法返回 JSON；失败时 rc 携带专用
     *         错误码、payload 为诊断文本。
     */
    [[nodiscard]]
    auto obj_call(
        Face                    face,
        ObjClass                cls,
        std::int32_t            token,
        std::string_view        method,
        std::span<const ObjArg> args) -> ObjOutcome
    {
        return detail::call_object(face, cls, token, method, args);
    }

    /**
     * @brief ObjDestroy 通道原语：垫片拆除三件套（条目移除 →
     *        OnFinalRelease → GCHandle.Free）。
     *
     * 正常生命周期由 CsRef 归零路径独占；本原语的直接调用属于协议测试
     * 面（陈旧句柄验证）。坏句柄/已失效句柄返回专用错误码。
     */
    [[nodiscard]]
    auto obj_destroy(Face face, std::int32_t token) -> std::int32_t
    {
        return detail::destroy_object(face, token);
    }

} // namespace cg::util::cshost::protocol_test

// ---------------------------------------------------------------------------
// CsRef 成员定义（平台无关：只操作句柄盒与不导出的协议实现函数；拆除
// 动作经 drop_handle_last 分支供给）。
// ---------------------------------------------------------------------------
namespace cg::util::cshost
{

    /** 句柄接管的模块内部工厂（CsRef 的友元面：open_* 经它把新建的句柄
     *  装进 CsRef；私有构造不落进导出面）。 */
    struct CsRefFactory
    {
        /**
         * @brief 接管一个刚建成的句柄盒：计数从此归句柄引用计数所有。
         *
         * @internal 显式交出所有权：盒子的生死改由计数决定（归零时
         * drop_handle_last 回收），调用方手里的唯一指针就此放手。
         */
        static auto adopt(std::unique_ptr<HandleBox> box) -> CsRef
        {
            return CsRef{box.release()};
        }
    };

    CsRef::CsRef(const CsRef& other) noexcept : box_{other.box_}
    {
        if (box_ != nullptr)
        {
            box_->refs.fetch_add(1, std::memory_order_relaxed);
        }
    }

    CsRef::CsRef(CsRef&& other) noexcept
        : box_{std::exchange(other.box_, nullptr)}
    {
    }

    CsRef& CsRef::operator=(const CsRef& other) noexcept
    {
        if (this != &other)
        {
            // 先增后减：自赋值安全，且源仍持有时盒不会中途归零。
            if (other.box_ != nullptr)
            {
                other.box_->refs.fetch_add(1, std::memory_order_relaxed);
            }
            if (box_ != nullptr
                && box_->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                drop_handle_last(box_);
            }
            box_ = other.box_;
        }
        return *this;
    }

    CsRef& CsRef::operator=(CsRef&& other) noexcept
    {
        if (this != &other)
        {
            if (box_ != nullptr
                && box_->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                drop_handle_last(box_);
            }
            box_ = std::exchange(other.box_, nullptr);
        }
        return *this;
    }

    CsRef::~CsRef()
    {
        if (box_ != nullptr
            && box_->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            drop_handle_last(box_);
        }
    }

    auto CsRef::valid() const noexcept -> bool { return box_ != nullptr; }

    auto CsRef::face() const noexcept -> Face
    {
        return box_ != nullptr ? box_->face : Face::SelectString;
    }

    auto CsRef::obj_class() const noexcept -> ObjClass
    {
        return box_ != nullptr ? box_->cls : ObjClass::SelectStringCore;
    }

    auto CsRef::token() const noexcept -> std::int32_t
    {
        return box_ != nullptr ? box_->token : 0;
    }

    void CsRef::abandon() noexcept
    {
        if (box_ != nullptr)
        {
            // 会话级单向闩；与归零析构的跨线程顺序由 refs 的原子
            // 读写链保证（seq_cst 省去精细论证，abandon 是一次性动作）。
            box_->stale.store(true, std::memory_order_seq_cst);
        }
    }

    auto CsRef::call(std::string_view method, std::span<const ObjArg> args)
        const -> ObjOutcome
    {
        if (box_ == nullptr)
        {
            return ObjOutcome{
                .rc = static_cast<std::int32_t>(ObjErr::LineUnavailable)};
        }
        if (box_->stale.load(std::memory_order_seq_cst))
        {
            return ObjOutcome{
                .rc = static_cast<std::int32_t>(ObjErr::StaleHandle),
                .payload = "session abandoned (watchdog short-circuit)"};
        }
        return detail::call_object(
            box_->face,
            box_->cls,
            box_->token,
            method,
            args);
    }

} // namespace cg::util::cshost

// ---------------------------------------------------------------------------
// Windows 实现。
// ---------------------------------------------------------------------------
#if defined(_WIN32)

namespace cg::util::cshost
{

    namespace
    {

        /**
         * @brief 加载前微秒级预筛：命令文本是否提及 Select-String / sls。
         *
         * 字节级大小写不敏感扫描；三字母别名 sls 要求词边界（前后字节不是
         * 字母/数字/下划线/连字符），避免把普通子串误当命中。预筛只是成本
         * 闸门，误命中最多白付一次引擎解析，方向安全。
         */
        [[nodiscard]]
        auto mentions_search_cmdlet(std::string_view text) -> bool
        {
            constexpr std::string_view needle = "select-string";
            if (text.size() < 3)
            {
                return false;
            }
            // 循环上界按三字母别名（短于 select-string 的命令也必须能命中）。
            for (std::size_t i = 0; i + 3 <= text.size(); ++i)
            {
                if (i + needle.size() <= text.size())
                {
                    bool match = true;
                    for (std::size_t j = 0; j < needle.size(); ++j)
                    {
                        if (ascii_lower_byte(text[i + j]) != needle[j])
                        {
                            match = false;
                            break;
                        }
                    }
                    if (match)
                    {
                        return true;
                    }
                }
                // 独立词 "sls"。
                if (ascii_lower_byte(text[i]) == 's'
                    && ascii_lower_byte(text[i + 1]) == 'l'
                    && ascii_lower_byte(text[i + 2]) == 's')
                {
                    const bool left_ok =
                        i == 0 || !is_command_word_byte(text[i - 1]);
                    const bool right_ok = i + 3 >= text.size()
                                          || !is_command_word_byte(text[i + 3]);
                    if (left_ok && right_ok)
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        /// 建一个装着刚建成的垫片句柄的计数盒（计数 1）。开门函数经工厂
        /// 把它接管成 CsRef。
        [[nodiscard]]
        auto make_box(Face face, ObjClass cls, std::int32_t token)
            -> std::unique_ptr<HandleBox>
        {
            auto box = std::make_unique<HandleBox>();
            box->face = face;
            box->cls = cls;
            box->token = token;
            return box;
        }

    } // namespace

    namespace detail
    {

        auto create_object(
            Face              face,
            ObjClass          cls,
            std::wstring_view assembly_dir) -> std::int32_t
        {
            EngineState* state = ensure_face(face);
            if (state == nullptr)
            {
                return static_cast<std::int32_t>(ObjErr::LineUnavailable);
            }
            const std::string payload = build_create_payload(cls, assembly_dir);
            ObjOutcome        outcome;
            if (state->route == Route::Clr51)
            {
                outcome = invoke_51(
                    *state,
                    small_view, // 构造载荷短（类名 + 目录），恒小档
                    L"ObjCreate",
                    cg::util::platform::widen_utf8(payload));
            }
            else
            {
                outcome = invoke_7(state->create7, payload);
            }
            if (outcome.rc > 0)
            {
                return outcome.rc; // 正数即句柄 token
            }
            return outcome.rc == 0 ? static_cast<std::int32_t>(ObjErr::Channel)
                                   : outcome.rc;
        }

        auto call_object(
            Face                    face,
            ObjClass                cls,
            std::int32_t            token,
            std::string_view        method,
            std::span<const ObjArg> args) -> ObjOutcome
        {
            EngineState* state = ensure_face(face);
            if (state == nullptr)
            {
                return ObjOutcome{
                    .rc = static_cast<std::int32_t>(ObjErr::LineUnavailable)};
            }
            const std::string payload = build_call_payload(token, method, args);
            if (state->route == Route::Clr51)
            {
                return invoke_51(
                    *state,
                    layout_of(cls),
                    L"ObjCall",
                    cg::util::platform::widen_utf8(payload));
            }
            return invoke_7(state->call7, payload);
        }

        auto destroy_object(Face face, std::int32_t token) -> std::int32_t
        {
            EngineState* state = ensure_face(face);
            if (state == nullptr)
            {
                return static_cast<std::int32_t>(ObjErr::LineUnavailable);
            }
            if (state->route == Route::Clr51)
            {
                return invoke_destroy_51(*state, token);
            }
            const std::string token_text = std::format("{}", token);
            return invoke_7(state->destroy7, token_text).rc;
        }

    } // namespace detail

    auto open_select_string() -> std::optional<CsRef>
    {
        const std::int32_t token = detail::create_object(
            Face::SelectString,
            ObjClass::SelectStringCore,
            {});
        if (token <= 0)
        {
            return std::nullopt;
        }
        return CsRefFactory::adopt(
            make_box(Face::SelectString, ObjClass::SelectStringCore, token));
    }

    auto try_open_msbuild_eval(std::wstring_view assembly_dir)
        -> std::expected<CsRef, std::int32_t>
    {
        const std::int32_t token = detail::create_object(
            Face::Evaluation,
            ObjClass::MsbuildEval,
            assembly_dir);
        if (token <= 0)
        {
            return std::unexpected{token};
        }
        return CsRefFactory::adopt(
            make_box(Face::Evaluation, ObjClass::MsbuildEval, token));
    }

    void drop_handle_last(HandleBox* box)
    {
        // 计数盒由唯一指针持有：拆除动作抛出也照样回收。
        const std::unique_ptr<HandleBox> owner{box};
        // 看门狗短路路径（stale 闩）：只弃计数、不拆除——垫片孤儿线程仍
        // 在使用对象，拆除等于对托管对象的 use-after-free；对象与孤儿线
        // 程一起活到进程退出。
        if (box->stale.load(std::memory_order_seq_cst))
        {
            return;
        }
        // 归零拆除：垫片三件套（条目移除 → OnFinalRelease → GCHandle.Free）。
        // 失败（垫片侧已先行失效等）不再有重试语义——token 已在垫片侧死
        // 亡，计数盒就地回收。
        //
        // 本函数在析构链里运行，而这次跨语言调用内部会分配内存、可能抛
        // 出；异常不得从析构逃逸（逃逸等于终止进程），就地吞掉。吞掉之后
        // 拆除没有做成，垫片侧的条目随进程退出回收。
        try
        {
            static_cast<void>(detail::destroy_object(box->face, box->token));
        }
        catch (...)
        {
        }
    }

    auto parse_via_engine(std::string_view ps_script_utf8)
        -> std::optional<std::string>
    {
        if (!mentions_search_cmdlet(ps_script_utf8))
        {
            return std::nullopt; // 预筛：未提及查找 cmdlet，零成本退场
        }
        // Select-String 面短会话：开句柄 → 单次 ObjCall → RAII 析构
        // 归零拆除（通道成本与历史单函数协议同为共享内存往返级）。
        std::optional<CsRef> session = open_select_string();
        if (!session.has_value())
        {
            return std::nullopt;
        }
        const ObjArg argv[]{{"script", ps_script_utf8}};
        ObjOutcome   outcome = session->call("Extract", argv);
        if (!outcome.ok())
        {
            return std::nullopt; // 通道/方法失败：快速否决（既定口径）
        }
        return std::move(outcome.payload);
    }

    auto last_route() -> Route { return detail::shell_state().route; }

    auto last_detail() -> std::string_view
    {
        return detail::shell_state().detail;
    }

    auto face_detail(Face face) -> std::string_view
    {
        return detail::face_state(face).detail;
    }

    void reset_for_tests()
    {
        for (detail::EngineState* state :
             {&detail::shell_state(), &detail::eval_state()})
        {
            const std::scoped_lock lock{state->mutex};
            state->resolved = false;
            state->route = Route::None;
            state->detail.clear();
        }
    }

} // namespace cg::util::cshost

// ---------------------------------------------------------------------------
// POSIX 桩：路线不可用（Windows 专属能力）。
// ---------------------------------------------------------------------------
#else

namespace cg::util::cshost
{

    void drop_handle_last(HandleBox* box)
    {
        // 无垫片可拆：计数盒由唯一指针持有，随本函数返回回收（stale 闩的
        // 语义同 Windows：不拆除）。
        const std::unique_ptr<HandleBox> owner{box};
    }

    auto parse_via_engine(std::string_view /*ps_script_utf8*/)
        -> std::optional<std::string>
    {
        return std::nullopt;
    }

    auto last_route() -> Route { return Route::None; }

    auto last_detail() -> std::string_view { return {}; }

    auto face_detail(Face /*face*/) -> std::string_view { return {}; }

    void reset_for_tests() {}

    auto open_select_string() -> std::optional<CsRef> { return std::nullopt; }

    auto try_open_msbuild_eval(std::wstring_view /*assembly_dir*/)
        -> std::expected<CsRef, std::int32_t>
    {
        return std::unexpected{
            static_cast<std::int32_t>(ObjErr::LineUnavailable)};
    }

    namespace detail
    {

        auto create_object(
            Face /*face*/,
            ObjClass /*cls*/,
            std::wstring_view /*assembly_dir*/) -> std::int32_t
        {
            return static_cast<std::int32_t>(ObjErr::LineUnavailable);
        }

        auto call_object(
            Face /*face*/,
            ObjClass /*cls*/,
            std::int32_t /*token*/,
            std::string_view /*method*/,
            std::span<const ObjArg> /*args*/) -> ObjOutcome
        {
            return ObjOutcome{
                .rc = static_cast<std::int32_t>(ObjErr::LineUnavailable)};
        }

        auto destroy_object(Face /*face*/, std::int32_t /*token*/)
            -> std::int32_t
        {
            return static_cast<std::int32_t>(ObjErr::LineUnavailable);
        }

    } // namespace detail

} // namespace cg::util::cshost

#endif // defined(_WIN32)
