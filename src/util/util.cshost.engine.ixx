module;
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// objbase 提供 IUnknown/GUID 与 interface 宏与 CoTaskMemFree（CLR 宿主
// COM 接口自声明的基类与类型来源、COM 内存释放）。
#include <objbase.h>
#else
// POSIX 分支：进程内 C# 对象宿主路线整体不可用（Windows 专属能力），
// 全部入口返回不可用。
#endif

/**
 * @module cg.util.cshost.engine
 *
 * @brief 进程级引擎状态与两条线的类型声明：CLR 宿主最小 COM 接口自声明、hostfxr
 *        函数指针类型、拥有型别名、引擎状态与三个取状态函数、环境变量与系统位置
 *        探测、诊断链追加。Windows 专属：非 Windows 平台上整个单元为空。
 *
 * @internal
 * 接口方法序逐字取自 Windows SDK 的 metahost.h / mscoree.h，避免依赖 NETFXSDK
 * 的存在性；hostfxr 函数指针类型取自官方 hostfxr.h / coreclr_delegates.h 规格。
 */
export module cg.util.cshost.engine;

import std;
import cg.util.cshost.model;
import cg.util.platform;
import cg.util.handle;

#if defined(_WIN32)

export namespace cg::util::cshost
{
    namespace detail
    {

        // —— CLR 宿主最小 COM 接口自声明（方法序逐字对齐 SDK 头，见模块注释）。

        interface IMyICLRMetaHost : public IUnknown
        {
            virtual HRESULT STDMETHODCALLTYPE
            GetRuntime(LPCWSTR pwzVersion, REFIID riid, LPVOID * ppRuntime) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetVersionFromFile(
                LPCWSTR pwzFilePath,
                LPWSTR  pwzBuffer,
                DWORD * pcchBuffer) = 0;
            virtual HRESULT STDMETHODCALLTYPE EnumerateInstalledRuntimes(
                IUnknown * *ppEnumerator) = 0;
            virtual HRESULT STDMETHODCALLTYPE EnumerateLoadedRuntimes(
                HANDLE hndProcess,
                IUnknown * *ppEnumerator) = 0;
            virtual HRESULT STDMETHODCALLTYPE RequestRuntimeLoadedNotification(
                void* pCallbackFunction) = 0;
            virtual HRESULT STDMETHODCALLTYPE QueryLegacyV2RuntimeBinding(
                REFIID riid,
                LPVOID * ppUnk) = 0;
            virtual HRESULT STDMETHODCALLTYPE ExitProcess(INT32 iExitCode) = 0;
        };

        interface IMyICLRRuntimeInfo : public IUnknown
        {
            virtual HRESULT STDMETHODCALLTYPE GetVersionString(
                LPWSTR pwzBuffer,
                DWORD * pcchBuffer) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetRuntimeDirectory(
                LPWSTR pwzBuffer,
                DWORD * pcchBuffer) = 0;
            virtual HRESULT STDMETHODCALLTYPE IsLoaded(
                HANDLE hndProcess,
                BOOL * pbLoaded) = 0;
            virtual HRESULT STDMETHODCALLTYPE LoadErrorString(
                UINT   iResourceID,
                LPWSTR pwzBuffer,
                DWORD * pcchBuffer,
                LONG iLocaleID) = 0;
            virtual HRESULT STDMETHODCALLTYPE LoadLibrary(
                LPCWSTR pwzDllName,
                HMODULE * phndModule) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetProcAddress(
                LPCSTR pszProcName,
                LPVOID * ppProc) = 0;
            virtual HRESULT STDMETHODCALLTYPE
            GetInterface(REFCLSID rclsid, REFIID riid, LPVOID * ppUnk) = 0;
            virtual HRESULT STDMETHODCALLTYPE IsLoadable(BOOL * pbLoadable) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetDefaultStartupFlags(
                DWORD   dwStartupFlags,
                LPCWSTR pwzHostConfigFile) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetDefaultStartupFlags(
                DWORD * pdwStartupFlags,
                LPWSTR pwzHostConfigFile,
                DWORD * pcchHostConfigFile) = 0;
            virtual HRESULT STDMETHODCALLTYPE BindAsLegacyV2Runtime() = 0;
            virtual HRESULT STDMETHODCALLTYPE IsStarted(
                BOOL * pbStarted,
                DWORD * pdwStartupFlags) = 0;
        };

        interface IMyICLRRuntimeHost : public IUnknown
        {
            virtual HRESULT STDMETHODCALLTYPE Start() = 0;
            virtual HRESULT STDMETHODCALLTYPE Stop() = 0;
            virtual HRESULT STDMETHODCALLTYPE SetHostControl(
                void* pHostControl) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetCLRControl(
                void** pCLRControl) = 0;
            virtual HRESULT STDMETHODCALLTYPE UnloadAppDomain(
                DWORD dwAppDomainId,
                BOOL  fWaitUntilDone) = 0;
            virtual HRESULT STDMETHODCALLTYPE ExecuteInAppDomains(
                DWORD dwAppDomainId,
                void* pCallback,
                void* cookie) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetCurrentAppDomainId(
                DWORD * pdwAppDomainId) = 0;
            virtual HRESULT STDMETHODCALLTYPE ExecuteApplication(
                LPCWSTR pwzAppFullName,
                DWORD   dwManifestPaths,
                LPCWSTR * ppwzManifestPaths,
                DWORD dwActivationData,
                LPCWSTR * ppwzActivationData,
                int* pReturnValue) = 0;
            virtual HRESULT STDMETHODCALLTYPE ExecuteInDefaultAppDomain(
                LPCWSTR pwzAssemblyPath,
                LPCWSTR pwzTypeName,
                LPCWSTR pwzMethodName,
                LPCWSTR pwzArgument,
                DWORD * pReturnValue) = 0;
        };

        // —— hostfxr 最小函数指针类型（官方 hostfxr.h / coreclr_delegates.h
        //    规格的自声明；char_t 在 Windows 上是 wchar_t）。

        using HxHandle = void*;

        using HxInitFn = std::int32_t(__stdcall*)(
            const wchar_t* runtime_config,
            const void*    parameters,
            HxHandle*      host_context);
        using HxDelegateFn = std::int32_t(__stdcall*)(
            HxHandle host_context,
            int      delegate_type,
            void**   delegate);
        using HxCloseFn = std::int32_t(__stdcall*)(HxHandle host_context);
        using HxLoadAssemblyFn = std::int32_t(__stdcall*)(
            const wchar_t* assembly_path,
            const wchar_t* type_name,
            const wchar_t* method_name,
            const wchar_t* delegate_type_name,
            void*          reserved,
            void**         delegate);

        constexpr int HDT_LOAD_ASSEMBLY_AND_GET_FUNCTION_POINTER = 5;

        // 拥有型别名：动态库句柄、组件对象接口指针、共享内存视图、跨语言
        // 接口交回的内存。取到即接管，释放调用只在删除器的函数体里。模块
        // 句柄本身就是指针，拥有型指针按它指向的类型建，所以先取出该类型。
        using ModulePointee = std::remove_pointer_t<HMODULE>;
        using Module = handle::OwnedPtr<ModulePointee, handle::ModuleDeleter>;
        using MapView = handle::OwnedPtr<void, handle::ViewDeleter>;
        using CoTaskMem = handle::OwnedPtr<void, handle::CoTaskMemDeleter>;
        template <typename Interface>
        using ComPtr = handle::OwnedPtr<Interface, handle::ComReleaser>;

        /**
         * @brief hostfxr 运行时上下文的删除器：连同关闭它的函数一起记下。
         *
         * @internal
         * 上下文与它的关闭函数出自同一个库，必须成对持有。hostfxr 的契约
         * 是委托取出之后上下文就可以关闭（委托指向已加载程序集里的代
         * 码），所以成功与失败两条路径都由拥有者析构关闭。关闭函数就是
         * hostfxr 库的 hostfxr_close 导出，成员名带上它，按名字检索释放
         * 调用时找得到删除器里的那一行。
         */
        struct HostfxrContextDeleter
        {
            HxCloseFn hostfxr_close = nullptr;

            auto operator()(void* context) const noexcept -> void
            {
                static_cast<void>(hostfxr_close(context));
            }
        };

        /** @brief hostfxr 运行时上下文的拥有者：析构时关闭上下文。 */
        using HostfxrContext = handle::OwnedPtr<void, HostfxrContextDeleter>;

        /// 7 线对象协议入口的函数指针形态（cdecl；x64 单一调用约定）。
        using ObjFn7 = int (*)(void* args, int args_size);

        /// 进程级引擎状态：一次性解析（成功与失败都记账，绝不重试慢路径）。
        /// Select-String 面与求值面各持一个实例（择线策略不同：前者四候选
        /// 降级链、后者钉 51 线），同进程内两面的 CLR/hostfxr 装载互不干扰。
        ///
        /// 按设计常驻、直到进程退出都不释放的资源在此集中登记。它们由装
        /// 载函数在全部步骤成功之后显式交出所有权，以裸句柄记在这里，退
        /// 出时由系统一并回收：
        /// - library：本面最近一次装载成功的动态库。7 线是 hostfxr.dll，
        ///   5.1 线是 mscoree.dll。两者拉起的运行时在进程里活到进程结束，
        ///   卸载它们是否安全没有验证过，所以沿用装载之后从不卸载的既有
        ///   行为。装载失败的库（导出没取齐、接口没拿到）不在此列，由装
        ///   载路径上的拥有者析构卸载。只有测试钩子会复位后换一条路线，
        ///   那时先前登记的库同样留在进程里。
        /// - clr：5.1 线的运行时宿主接口指针。它启动的运行时不可卸载，
        ///   垫片的每次调用都经它转进去，接口指针必须一直有效。
        /// - create7、call7、destroy7：7 线对象协议三件的函数指针。它们
        ///   指向已加载程序集里的代码，运行时上下文关闭之后仍然有效。
        struct EngineState
        {
            std::mutex  mutex;
            bool        resolved = false;
            Route       route = Route::None;
            std::string detail;
            // 5.1 路线的运行时宿主接口指针：装载成功时交出所有权，此后常驻。
            IMyICLRRuntimeHost* clr = nullptr;
            std::wstring        shim51_path;
            // 7 路线对象协议三件的函数指针（hostfxr 委托，进程级不卸载）。
            ObjFn7                     create7 = nullptr;
            ObjFn7                     call7 = nullptr;
            ObjFn7                     destroy7 = nullptr;
            std::atomic<std::uint64_t> map_seq{0};
            HMODULE                    library = nullptr;
        };

        auto shell_state() -> EngineState&
        {
            static EngineState state; // Select-String 面
            return state;
        }

        auto eval_state() -> EngineState&
        {
            static EngineState state; // 求值面（钉 51 线）
            return state;
        }

        /// 面到状态实例的映射（两面独立记账与择线）。
        auto face_state(Face face) -> EngineState&
        {
            return face == Face::Evaluation ? eval_state() : shell_state();
        }

        /// 读宽字符环境变量（512 缓冲）；未设置、读取失败或装不下时按缺失
        /// 处理（返回 nullopt）。本模块内一切系统位置都从环境变量推导
        /// （机器绝对路径禁令），溢出即缺失是该推导的既定口径。
        [[nodiscard]]
        auto env_var(const wchar_t* name) -> std::optional<std::wstring>
        {
            std::wstring raw(512, L'\0');
            const DWORD  n = GetEnvironmentVariableW(name, raw.data(), 512);
            if (n == 0 || n >= 512)
            {
                return std::nullopt;
            }
            return raw.substr(0, n);
        }

        /// %LOCALAPPDATA%（拿不到时空路径，调用方按失败处理）。
        [[nodiscard]]
        auto local_app_data() -> std::filesystem::path
        {
            const auto base = env_var(L"LOCALAPPDATA");
            return base.has_value() ? std::filesystem::path{*base}
                                    : std::filesystem::path{};
        }

        /// cshost 缓存根（%LOCALAPPDATA%/ccg/cshost；历史 pshost 目录在
        /// 模块更名后成孤儿，一次性重复制成本）。
        [[nodiscard]]
        auto cache_root() -> std::filesystem::path
        {
            return local_app_data() / L"ccg" / L"cshost";
        }

        /// 标准安装前缀下的子目录（%ProgramFiles%\<tail>；拿不到时空路径，
        /// 调用方按候选缺失处理）。机器绝对路径禁令（可移植性闸门）要求
        /// 一切系统位置从环境变量推导。
        [[nodiscard]]
        auto program_files_sub(const std::wstring& tail)
            -> std::filesystem::path
        {
            const auto root = env_var(L"ProgramFiles");
            return root.has_value() ? std::filesystem::path{*root} / tail
                                    : std::filesystem::path{};
        }

        /// 追加一条英文诊断进 detail 链（分号分隔；首条直接落位）。
        void append_detail(EngineState& state, const std::string& text)
        {
            if (!state.detail.empty())
            {
                state.detail += "; ";
            }
            state.detail += text;
        }

        /// 垫片缺席诊断（英文，进 detail 诊断链）：点名期望的
        /// dll 文件名与找过的可执行文件目录，并给出修复途径（同目录
        /// 直载是唯一装载路线，缺席即整条引擎路线不可用）。降级链的
        /// 多条候选共享同一缺席事实，重复装载只记一次。
        void note_shim_missing(EngineState& state, const wchar_t* stem)
        {
            const std::string dll_name =
                cg::util::platform::narrow_utf8(std::wstring_view{stem})
                + ".dll";
            const std::string tag = "shim " + dll_name + " missing";
            if (state.detail.find(tag) != std::string::npos)
            {
                return;
            }
            const std::filesystem::path dir =
                cg::util::platform::executable_path().parent_path();
            std::string text = tag;
            text += dir.empty()
                        ? "; executable directory unavailable"
                        : "; looked in \""
                              + cg::util::platform::narrow_utf8(dir.wstring())
                              + "\"";
            text += "; reinstall the published layout or rebuild so the "
                    "shim dll is copied beside the executable";
            append_detail(state, text);
        }

    } // namespace detail

} // namespace cg::util::cshost

#endif // defined(_WIN32)
