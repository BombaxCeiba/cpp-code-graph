module;
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// objbase 提供 IUnknown/GUID 与 interface 宏（CLR 宿主 COM 接口自
// 声明的基类与类型来源）。
#include <objbase.h>
#else
// POSIX 分支：进程内 C# 对象宿主路线整体不可用（Windows 专属能力），
// 全部入口返回不可用。
#endif

/**
 * @module cg.util.cshost.chain
 *
 * @brief 两条线的装载初始化与择线：hostfxr 装载、CLR 5.1 装载、测试钩子的路线禁
 *        用、Select-String 面的四候选降级链、求值面的钉线。Windows 专属：非
 *        Windows 平台上整个单元为空。
 */
export module cg.util.cshost.chain;

import std;
import cg.util.cshost.model;
import cg.util.cshost.engine;
import cg.util.cshost.hostfxr;
import cg.util.platform;
import cg.util.cstd;

#if defined(_WIN32)

namespace cg::util::cshost
{
    namespace
    {

        // GUID（逐字取自 SDK metahost.h / mscoree.h 的 EXTERN_GUID 定义）。
        constexpr GUID CLSID_CLR_META_HOST = {
            0x9280188d,
            0x0e8e,
            0x4867,
            {0xb3, 0x0c, 0x7f, 0xa8, 0x38, 0x84, 0xe8, 0xde}};
        constexpr GUID IID_CLR_META_HOST = {
            0xd332db9e,
            0xb9b3,
            0x4125,
            {0x82, 0x07, 0xa1, 0x48, 0x84, 0xf5, 0x32, 0x16}};
        constexpr GUID IID_CLR_RUNTIME_INFO = {
            0xbd39d1d2,
            0xba2f,
            0x486a,
            {0x89, 0xb0, 0xb4, 0xb0, 0xcb, 0x46, 0x68, 0x91}};
        constexpr GUID CLSID_CLR_RUNTIME_HOST = {
            0x90f1a06e,
            0x7712,
            0x4762,
            {0x86, 0xb5, 0x7a, 0x5e, 0xba, 0x6b, 0xdb, 0x02}};
        constexpr GUID IID_CLR_RUNTIME_HOST = {
            0x90f1a06c,
            0x7712,
            0x4762,
            {0x86, 0xb5, 0x7a, 0x5e, 0xba, 0x6b, 0xdb, 0x02}};

        /// UNMANAGEDCALLERSONLY_METHOD 哨兵（coreclr_delegates.h 定义为
        /// (const char_t*)-1）。指针整转不可用于常量表达式，经函数取值。
        [[nodiscard]]
        auto unmanaged_callers_only_marker() -> const wchar_t*
        {
            return reinterpret_cast<const wchar_t*>(
                static_cast<std::uintptr_t>(-1));
        }

        /// 可执行文件同目录的垫片 dll（唯一装载路线：同目录直载）。
        ///
        /// 发布面（cmake/Install.cmake 的安装规则）与开发构建树
        /// （src/CMakeLists.txt 的 POST_BUILD 拷贝）都把
        /// ccg-cshost51/7.dll 放在可执行文件同级目录，存在且尺寸
        /// 非零即直载；缺席（构建机工具线不完整或布局被拆散）时该
        /// 路线不可用，诊断经 note_shim_missing 进 detail 链。
        [[nodiscard]]
        auto bundled_shim(const wchar_t* stem)
            -> std::optional<std::filesystem::path>
        {
            const std::filesystem::path exe =
                cg::util::platform::executable_path();
            if (exe.empty())
            {
                return std::nullopt; // 平台查询失败：无法定位同目录
            }
            const std::filesystem::path dll =
                exe.parent_path() / (std::wstring{stem} + L".dll");
            std::error_code ec;
            if (!std::filesystem::is_regular_file(dll, ec) || ec)
            {
                return std::nullopt;
            }
            const auto size = std::filesystem::file_size(dll, ec);
            if (ec || size == 0)
            {
                return std::nullopt; // 零尺寸按缺席处理（半成品占位）
            }
            return dll;
        }

    } // namespace
} // namespace cg::util::cshost

export namespace cg::util::cshost
{
    namespace detail
    {

        /// hostfxr 候选初始化（成功后 EngineState 持对象协议三件的
        /// 函数指针）。
        [[nodiscard]]
        auto init_hostfxr(
            EngineState&       state,
            const HostfxrPlan& plan,
            Route              route) -> bool
        {
            if (state.create7 != nullptr && state.call7 != nullptr
                && state.destroy7 != nullptr)
            {
                // 已装委托复用：hostfxr 的运行时初始化是进程级一次
                // （同进程二次 hostfxr_initialize_for_runtime_config 必
                // 失败），而委托指向已加载程序集的代码、context 关闭后
                // 仍有效——reset_for_tests 的"引擎句柄不卸载、只重走
                // 记账"语义靠复用兑现，否则复位后重走降级链会假性
                // miss 并静默降级 5.1。
                state.route = route;
                return true;
            }
            if (std::error_code ec; !std::filesystem::exists(plan.hostfxr, ec))
            {
                return false;
            }
            const auto shim = bundled_shim(L"ccg-cshost7");
            if (!shim.has_value())
            {
                note_shim_missing(state, L"ccg-cshost7");
                return false;
            }
            // 库一取到就交给拥有者：下面任何一步失败，都由它的析构卸载。
            Module library = Module::adopt(LoadLibraryW(plan.hostfxr.c_str()));
            if (!library)
            {
                return false;
            }
            const auto init = reinterpret_cast<HxInitFn>(GetProcAddress(
                library.get(),
                "hostfxr_initialize_for_runtime_config"));
            const auto get_delegate = reinterpret_cast<HxDelegateFn>(
                GetProcAddress(library.get(), "hostfxr_get_runtime_delegate"));
            // 关闭函数按它在本库里的导出名命名：按名字检索释放调用时找得
            // 到它。它的调用只出现在运行时上下文拥有者的析构里。
            const auto hostfxr_close = reinterpret_cast<HxCloseFn>(
                GetProcAddress(library.get(), "hostfxr_close"));
            if (init == nullptr || get_delegate == nullptr
                || hostfxr_close == nullptr)
            {
                return false;
            }
            // shim 的 AssemblyResolve 按 CCG_PSHOME 找 SMA 全家桶。
            SetEnvironmentVariableW(L"CCG_PSHOME", plan.pshome.c_str());

            // 上下文直接由拥有者接住，连同关闭它的函数：取委托失败、三件
            // 没取齐、以及成功之后的收尾，都由它的析构关闭上下文。
            HostfxrContext context_owner{HostfxrContextDeleter{hostfxr_close}};
            if (init(plan.rtconfig.c_str(), nullptr, &context_owner) != 0
                || !context_owner)
            {
                return false;
            }
            void* loader = nullptr;
            if (get_delegate(
                    context_owner.get(),
                    HDT_LOAD_ASSEMBLY_AND_GET_FUNCTION_POINTER,
                    &loader)
                    != 0
                || loader == nullptr)
            {
                return false;
            }
            const auto load = reinterpret_cast<HxLoadAssemblyFn>(loader);
            // 对象协议三件逐一取 [UnmanagedCallersOnly] 原生指针；三件
            // 必须齐活才算该线可用（残缺线不可分派）。
            void* create = nullptr;
            void* call = nullptr;
            void* destroy = nullptr;
            if (load(
                    shim->c_str(),
                    L"CcgCsHost7.NativeEntry, ccg-cshost7",
                    L"ObjCreate",
                    unmanaged_callers_only_marker(),
                    nullptr,
                    &create)
                    != 0
                || create == nullptr
                || load(
                       shim->c_str(),
                       L"CcgCsHost7.NativeEntry, ccg-cshost7",
                       L"ObjCall",
                       unmanaged_callers_only_marker(),
                       nullptr,
                       &call)
                       != 0
                || call == nullptr
                || load(
                       shim->c_str(),
                       L"CcgCsHost7.NativeEntry, ccg-cshost7",
                       L"ObjDestroy",
                       unmanaged_callers_only_marker(),
                       nullptr,
                       &destroy)
                       != 0
                || destroy == nullptr)
            {
                return false;
            }
            state.create7 = reinterpret_cast<ObjFn7>(create);
            state.call7 = reinterpret_cast<ObjFn7>(call);
            state.destroy7 = reinterpret_cast<ObjFn7>(destroy);
            state.route = route;
            // 显式交出所有权：hostfxr 库按设计常驻到进程退出，理由见
            // EngineState 的登记。此后它由引擎状态以裸句柄持有，本函数的
            // 拥有者析构时不再卸载它。
            state.library = library.release();
            return true;
        }

        /// 5.1 主路径初始化（mscoree → CLR 4.0 → GAC 引擎）。
        ///
        /// 各步失败都把含错误码数值的原因经 append_detail 追加进
        /// detail 链：求值面钉此线，失败即整面不可用，无降级链兜底，
        /// 诊断必须能指认卡在哪一步。
        [[nodiscard]]
        auto init_clr51(EngineState& state) -> bool
        {
            const auto shim = bundled_shim(L"ccg-cshost51");
            if (!shim.has_value())
            {
                note_shim_missing(state, L"ccg-cshost51");
                return false;
            }
            // 库一取到就交给拥有者：下面任何一步失败，都由它的析构卸载。
            Module mscoree = Module::adopt(LoadLibraryW(L"mscoree.dll"));
            if (!mscoree)
            {
                const DWORD gle = GetLastError();
                append_detail(
                    state,
                    std::format(
                        "clr51: LoadLibraryW(mscoree.dll) failed "
                        "(GetLastError={})",
                        static_cast<unsigned>(gle)));
                return false;
            }
            using CreateInstanceFn =
                HRESULT(__stdcall*)(REFCLSID, REFIID, LPVOID*);
            const auto create_instance = reinterpret_cast<CreateInstanceFn>(
                GetProcAddress(mscoree.get(), "CLRCreateInstance"));
            if (create_instance == nullptr)
            {
                const DWORD gle = GetLastError();
                append_detail(
                    state,
                    std::format(
                        "clr51: CLRCreateInstance export missing "
                        "(GetLastError={})",
                        static_cast<unsigned>(gle)));
                return false;
            }
            // 接口指针直接由拥有者接住：后面的步骤失败时，它们随本函数返
            // 回放手；成功时运行时宿主接口指针显式交给引擎状态。
            ComPtr<IMyICLRMetaHost> meta;
            const HRESULT           hr_meta = create_instance(
                CLSID_CLR_META_HOST,
                IID_CLR_META_HOST,
                reinterpret_cast<LPVOID*>(&meta));
            if (FAILED(hr_meta))
            {
                append_detail(
                    state,
                    std::format(
                        "clr51: CLRCreateInstance failed (hr=0x{:08x})",
                        static_cast<unsigned>(hr_meta)));
                return false;
            }
            ComPtr<IMyICLRRuntimeInfo> info;
            const HRESULT              hr_runtime = meta->GetRuntime(
                L"v4.0.30319",
                IID_CLR_RUNTIME_INFO,
                reinterpret_cast<LPVOID*>(&info));
            if (FAILED(hr_runtime))
            {
                append_detail(
                    state,
                    std::format(
                        "clr51: GetRuntime(v4.0.30319) failed (hr=0x{:08x})",
                        static_cast<unsigned>(hr_runtime)));
                return false;
            }
            ComPtr<IMyICLRRuntimeHost> host;
            const HRESULT              hr_host = info->GetInterface(
                CLSID_CLR_RUNTIME_HOST,
                IID_CLR_RUNTIME_HOST,
                reinterpret_cast<LPVOID*>(&host));
            if (FAILED(hr_host))
            {
                append_detail(
                    state,
                    std::format(
                        "clr51: GetInterface(runtime host) failed "
                        "(hr=0x{:08x})",
                        static_cast<unsigned>(hr_host)));
                return false;
            }
            const HRESULT hr_start = host->Start();
            if (FAILED(hr_start))
            {
                append_detail(
                    state,
                    std::format(
                        "clr51: ICLRRuntimeHost::Start failed (hr=0x{:08x})",
                        static_cast<unsigned>(hr_start)));
                return false;
            }
            // 垫片路径先拷好：拷贝可能抛出，抛出时引擎状态还没有被动过。
            std::wstring shim_path = shim->wstring();
            state.shim51_path = std::move(shim_path);
            state.route = Route::Clr51;
            // 显式交出所有权：运行时宿主接口指针与 mscoree 库按设计常驻到
            // 进程退出，理由见 EngineState 的登记。元宿主与运行时信息两个
            // 接口指针只用来取得宿主接口，取得之后随本函数返回放手。
            state.clr = host.release();
            state.library = mscoree.release();
            return true;
        }

        /// 测试钩子：CCG_PSHOST_FORBID 逗号列表禁用指定路线（降级链注入）。
        /// 环境变量读取经仓内单点封装（MSVC 弃用警告在封装内规避）。
        [[nodiscard]]
        auto forbid_list() -> std::string
        {
            const auto value = cg::util::cstd::get_env("CCG_PSHOST_FORBID");
            return value.has_value() ? std::move(*value) : std::string{};
        }

        [[nodiscard]]
        auto route_forbidden(const char* name) -> bool
        {
            const std::string list = forbid_list();
            if (list.empty())
            {
                return false;
            }
            std::string_view items{list};
            if (items == "all")
            {
                return true;
            }
            std::size_t pos = 0;
            while (pos <= items.size())
            {
                const std::size_t      comma = items.find(',', pos);
                const std::string_view token = items.substr(
                    pos,
                    comma == std::string_view::npos ? std::string_view::npos
                                                    : comma - pos);
                if (token == name || token == "all")
                {
                    return true;
                }
                if (comma == std::string_view::npos)
                {
                    break;
                }
                pos = comma + 1;
            }
            return false;
        }

        /// 一次性解析降级链（装机版→独立 dotnet→商店版复制→5.1）。
        void resolve_chain(EngineState& state)
        {
            state.resolved = true;
            state.route = Route::None;
            state.detail.clear();
            const bool hostfxr_all = route_forbidden("hostfxr");
            if (!hostfxr_all && !route_forbidden("hostfxr-install"))
            {
                if (const auto plan = plan_from_dotnet_root(
                        program_files_sub(L"dotnet"),
                        L"install");
                    plan.has_value()
                    && init_hostfxr(state, *plan, Route::HostfxrInstall))
                {
                    append_detail(state, "install:ok");
                    return;
                }
                append_detail(state, "install:miss");
            }
            if (!hostfxr_all && !route_forbidden("hostfxr-standalone"))
            {
                const wchar_t* roots[] = {L"DOTNET_ROOT", L"DOTNET_ROOT_64"};
                for (const wchar_t* var : roots)
                {
                    const auto root = env_var(var);
                    if (!root.has_value())
                    {
                        continue;
                    }
                    if (const auto plan = plan_from_dotnet_root(
                            std::filesystem::path{*root},
                            L"standalone");
                        plan.has_value()
                        && init_hostfxr(state, *plan, Route::HostfxrStandalone))
                    {
                        append_detail(state, "standalone:ok");
                        return;
                    }
                }
                append_detail(state, "standalone:miss");
            }
            if (!hostfxr_all && !route_forbidden("hostfxr-store"))
            {
                if (const auto plan = plan_store_copy();
                    plan.has_value()
                    && init_hostfxr(state, *plan, Route::HostfxrStoreCopy))
                {
                    append_detail(state, "store:ok");
                    return;
                }
                append_detail(state, "store:miss");
            }
            if (!route_forbidden("clr51"))
            {
                if (init_clr51(state))
                {
                    append_detail(state, "clr51:ok");
                    return;
                }
                append_detail(state, "clr51:miss");
            }
            append_detail(state, "none");
        }

        /**
         * @brief 面的一次性择线（持锁解析；通道调用不持锁——垫片句柄表
         *        自带并发安全，51 线映射名经原子序号天然不冲突）。
         *
         * @return 择线成功（route 非 None）时返回状态实例；全链失败返回
         *         nullptr（诊断已进该面的 detail 链）。
         */
        auto ensure_face(Face face) -> EngineState*
        {
            EngineState&           state = face_state(face);
            const std::scoped_lock lock{state.mutex};
            if (!state.resolved)
            {
                if (face == Face::Evaluation)
                {
                    // 求值面钉 51 线：不走降级链（net472 程序集只有 CLR4
                    // 家族装得下）；clr51 的 FORBID 注入同获尊重（测试
                    // 可借此模拟 51 线缺席的装载失败形态）。
                    state.resolved = true;
                    state.route = Route::None;
                    state.detail.clear();
                    // 结局短码追加而非整体覆盖：init_clr51 失败时
                    // note_shim_missing 已把缺席指引写进 detail 链，
                    // 覆盖会让用户只剩一句无行动信息的短码（记法与
                    // resolve_chain 的 note 对齐）。
                    if (!route_forbidden("clr51") && init_clr51(state))
                    {
                        append_detail(state, "clr51:ok");
                    }
                    else
                    {
                        append_detail(state, "clr51:miss");
                    }
                }
                else
                {
                    resolve_chain(state);
                }
            }
            return state.route == Route::None ? nullptr : &state;
        }

    } // namespace detail

} // namespace cg::util::cshost

#endif // defined(_WIN32)
