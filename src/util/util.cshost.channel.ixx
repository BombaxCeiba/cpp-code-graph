module;
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// offsetof 的宏来源：宏不跨模块，用到它的单元要自己带。
#include <cstddef>
#else
// POSIX 分支：进程内 C# 对象宿主路线整体不可用（Windows 专属能力），
// 全部入口返回不可用。
#endif

/**
 * @module cg.util.cshost.channel
 *
 * @brief 两条线的通道：51 线共享内存通道（带载荷与拆除两种）、7 线结构体桥、通
 *        道布局档位、对象协议的命令载荷构造。Windows 专属：非 Windows 平台上整
 *        个单元为空。
 */
export module cg.util.cshost.channel;

import std;
import cg.util.cshost.engine;
import cg.util.cshost.model;
import cg.util.platform;
import cg.util.handle;
import cg.util.json;

#if defined(_WIN32)

export namespace cg::util::cshost
{
    namespace detail
    {

        // —— 7 线结构体桥（与 Cshost7Entry.cs 的 CcgCsCallV1 同构镜像；
        //    LayoutKind.Sequential 自然对齐，x64 上无填充）。未来加字段时
        //    旧垫片按 size 判据直接暴露 ABI 不匹配，绝不误读。
        struct NativeCallV1
        {
            std::uint32_t size;        // 调用方填结构体总字节数（判据字段）
            std::uint32_t abi_version; // 协议版本（当前 1）
            void*         cmd;         // 载荷指针（UTF-8 JSON / token 串）
            std::uint64_t cmd_len;     // 载荷字节数
            void*         out_slot;    // 出参槽：垫片就地写回结果指针
        };
        static_assert(sizeof(NativeCallV1) == 32, "结构体桥布局漂移");
        static_assert(offsetof(NativeCallV1, out_slot) == 24, "出参槽偏移漂移");

        constexpr std::uint32_t kAbiVersion7 = 1;

        // —— 51 线共享内存通道布局（与 Cshost51Entry.cs 逐常量一致）。
        //    结果区上限按句柄类分级：小档（SelectStringCore 与 ObjCreate）
        //    沿用历史单函数协议常量、行为零变化；大档（MsbuildEval 句柄）
        //    服务单工程事件量级。垫片从视图容量自证档位（容量 ≥ 大档
        //    全量即按大档解释），坏句柄路径不产生档位歧义。
        struct ChannelLayout
        {
            std::size_t cmd_cap;    // 命令区 wchar 容量
            std::size_t res_off;    // 结果区偏移（字节）
            std::size_t view_bytes; // 映射总大小（字节）
            std::size_t res_cap;    // 结果区容量（字节）
        };

        constexpr std::size_t CMD_OFF = 8; // 头部两个 int32

        inline constexpr ChannelLayout small_view{
            4096,
            CMD_OFF + 2 * 4096,
            CMD_OFF + 2 * 4096 + 65536,
            65536,
        };
        inline constexpr ChannelLayout large_view{
            65536,
            CMD_OFF + 2 * 65536,
            CMD_OFF + 2 * 65536 + 4 * 1024 * 1024,
            4 * 1024 * 1024,
        };

        // ---------------------------------------------------------------------
        // 51 线共享内存通道：命令区进（UTF-16 JSON）、结果区出（UTF-8）。
        // ---------------------------------------------------------------------

        /**
         * @brief 51 线带载荷通道（ObjCreate/ObjCall）。
         *
         * 每调用动态建命名映射（Local\ccgcs_<pid>_<seq>，进程内瞬态命名
         * 对象）；垫片按视图容量自证档位读取。rc 语义：0 成功（ObjCreate
         * 时正数 token 也经 rc 回传）、负数为垫片协议码或宿主侧通道码。
         */
        auto invoke_51(
            EngineState&         state,
            const ChannelLayout& layout,
            const wchar_t*       method,
            std::wstring_view    command_wide) -> ObjOutcome
        {
            if (command_wide.size() > layout.cmd_cap)
            {
                return ObjOutcome{
                    .rc = static_cast<std::int32_t>(ObjErr::CmdTooLarge)};
            }
            const std::uint64_t seq = state.map_seq.fetch_add(1);
            const std::wstring  map_name =
                std::format(L"Local\\ccgcs_{}_{}", GetCurrentProcessId(), seq);
            // 映射句柄与视图一取到就交给拥有者：视图先于句柄销毁，函数从
            // 任何一处返回都解除映射并关闭句柄。
            const handle::Owned map = handle::Owned::adopt(CreateFileMappingW(
                INVALID_HANDLE_VALUE,
                nullptr,
                PAGE_READWRITE,
                0,
                static_cast<DWORD>(layout.view_bytes),
                map_name.c_str()));
            if (!map.valid())
            {
                return ObjOutcome{
                    .rc = static_cast<std::int32_t>(ObjErr::Channel)};
            }
            const MapView view = MapView::adopt(
                MapViewOfFile(map.get(), FILE_MAP_ALL_ACCESS, 0, 0, 0));
            if (!view)
            {
                return ObjOutcome{
                    .rc = static_cast<std::int32_t>(ObjErr::Channel)};
            }
            ObjOutcome outcome;
            *static_cast<std::int32_t*>(view.get()) =
                static_cast<std::int32_t>(command_wide.size());
            if (!command_wide.empty())
            {
                memcpy(
                    static_cast<char*>(view.get()) + CMD_OFF,
                    command_wide.data(),
                    command_wide.size() * sizeof(wchar_t));
            }
            DWORD         ret = 0xFFFFFFFF;
            const HRESULT hr = state.clr->ExecuteInDefaultAppDomain(
                state.shim51_path.c_str(),
                L"CcgCsHost.Entry",
                method,
                map_name.c_str(),
                &ret);
            if (SUCCEEDED(hr))
            {
                outcome.rc = static_cast<std::int32_t>(ret);
                // 结果区在成功与失败两种形态都有产出（失败为诊断文本，
                // 溢出路径垫片不写头部、len 保持 0）。
                const std::int32_t len =
                    *(reinterpret_cast<const std::int32_t*>(view.get()) + 1);
                if (len >= 0 && static_cast<std::size_t>(len) <= layout.res_cap)
                {
                    const char* begin =
                        static_cast<const char*>(view.get()) + layout.res_off;
                    outcome.payload.assign(
                        begin,
                        static_cast<std::size_t>(len));
                }
                else if (len > 0)
                {
                    outcome.rc = static_cast<std::int32_t>(ObjErr::Channel);
                }
            }
            else
            {
                outcome.rc = static_cast<std::int32_t>(ObjErr::Channel);
            }
            return outcome;
        }

        /**
         * @brief 51 线拆除通道（ObjDestroy 的参数是 token 十进制串，
         *         直接作 ExecuteInDefaultAppDomain 实参，不经共享内存）。
         */
        auto invoke_destroy_51(EngineState& state, std::int32_t token)
            -> std::int32_t
        {
            const std::wstring token_text = std::format(L"{}", token);
            DWORD              ret = 0xFFFFFFFF;
            const HRESULT      hr = state.clr->ExecuteInDefaultAppDomain(
                state.shim51_path.c_str(),
                L"CcgCsHost.Entry",
                L"ObjDestroy",
                token_text.c_str(),
                &ret);
            if (FAILED(hr))
            {
                return static_cast<std::int32_t>(ObjErr::Channel);
            }
            return static_cast<std::int32_t>(ret);
        }

        /**
         * @brief 7 线结构体桥通道：载荷指针 + 字节数进出，出参槽就地
         *        写回结果指针（宿主读后经拥有者交还）。
         */
        auto invoke_7(ObjFn7 fn, std::string_view payload_utf8) -> ObjOutcome
        {
            NativeCallV1 call{};
            call.size = sizeof(NativeCallV1);
            call.abi_version = kAbiVersion7;
            call.cmd = const_cast<char*>(payload_utf8.data());
            call.cmd_len = payload_utf8.size();
            ObjOutcome outcome;
            outcome.rc = fn(&call, static_cast<int>(sizeof(NativeCallV1)));
            // 出参槽里的结果串一取到就交给拥有者：下面拷贝文本抛出时，它
            // 也随本函数交还。
            const CoTaskMem result = CoTaskMem::adopt(call.out_slot);
            if (result)
            {
                outcome.payload.assign(static_cast<const char*>(result.get()));
            }
            return outcome;
        }

        /// 对象类到垫片侧类名（ObjCreate 构造 JSON 的 "class" 值）。
        [[nodiscard]]
        constexpr auto class_name_of(ObjClass cls) -> std::string_view
        {
            return cls == ObjClass::SelectStringCore ? "SelectStringCore"
                                                     : "MsbuildEval";
        }

        /// ObjCreate 构造 JSON（经 json 门面构造；MsbuildEval 附程序集
        /// 目录的 UTF-8 形态——垫片反序列化还原为 UTF-16 串）。
        [[nodiscard]]
        auto build_create_payload(ObjClass cls, std::wstring_view assembly_dir)
            -> std::string
        {
            cg::util::json::Object req;
            req.set("class", class_name_of(cls));
            if (cls == ObjClass::MsbuildEval)
            {
                req.set(
                    "assembly_dir",
                    cg::util::platform::narrow_utf8(assembly_dir));
            }
            return cg::util::json::stringify(std::move(req));
        }

        /// ObjCall 命令 JSON（句柄 + 方法名 + 命名实参表）。
        [[nodiscard]]
        auto build_call_payload(
            std::int32_t            token,
            std::string_view        method,
            std::span<const ObjArg> args) -> std::string
        {
            cg::util::json::Object argv;
            for (const ObjArg& arg : args)
            {
                argv.set(arg.name, arg.value);
            }
            cg::util::json::Object req;
            req.set("handle", token);
            req.set("method", method);
            req.set("args", std::move(argv));
            return cg::util::json::stringify(std::move(req));
        }

        /// 句柄类对应的 51 线通道档位（小档 64KB / 大档 4MB）。
        [[nodiscard]]
        constexpr auto layout_of(ObjClass cls) -> const ChannelLayout&
        {
            return cls == ObjClass::MsbuildEval ? large_view : small_view;
        }

    } // namespace detail

} // namespace cg::util::cshost

#endif // defined(_WIN32)
