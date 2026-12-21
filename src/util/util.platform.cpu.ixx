module;
// x86 家族的 CPU 能力探测头（供批量位运算三档的分派探测；非 x86 不
// 定义 CG_CPUID_X86，探测恒回标量档）。
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64)                \
    || defined(_M_IX86)
#define CG_CPUID_X86 1
#if defined(_MSC_VER)
// __cpuidex 只在 <intrin.h> 里声明，_xgetbv 只在 <immintrin.h> 里：两个都要带。
#include <intrin.h>
#include <immintrin.h>
#else
#include <cpuid.h>
#endif
#endif

/**
 * @module cg.util.platform.cpu
 *
 * @brief 处理器能力探测：批量位运算可用的向量档位。
 */
export module cg.util.platform.cpu;

import std;

export namespace cg::util::platform
{

    namespace detail
    {

#if defined(CG_CPUID_X86)
        /**
         * @brief CPUID 四寄存器读取（x86 家族探测的内部工具）。
         *
         * @internal 两个编译器分支：MSVC 用 `<intrin.h>` 的
         * __cpuidex；GCC/Clang 用 `<cpuid.h>` 的 __get_cpuid_count（返回 0
         * 表示叶号超出该 处理器的最大叶，此时 out 保持调用方给的初值——探测按"无
         *           能力"处理，宁漏勿猜）。
         */
        // GCC 的 cpuid.h 将 __get_cpuid_count 声明为 static，调用留在本单元。
        void cpuid_regs(
            std::uint32_t leaf,
            std::uint32_t subleaf,
            std::uint32_t (&out)[4])
        {
#if defined(_MSC_VER)
            // __cpuidex 的数组参数是 int[4]：以局部 int 数组中转后按位回拷
            // （CPUID 各寄存器的位型解读全部在调用方，此处只搬运比特）。
            int regs[4] = {0, 0, 0, 0};
            __cpuidex(regs, static_cast<int>(leaf), static_cast<int>(subleaf));
            for (std::size_t i = 0; i < 4; ++i)
            {
                out[i] = static_cast<std::uint32_t>(regs[i]);
            }
#else
            (void)__get_cpuid_count(
                leaf,
                subleaf,
                &out[0],
                &out[1],
                &out[2],
                &out[3]);
#endif
        }

        /**
         * @brief 扩展控制寄存器 XCR0 的当前值。
         *
         * @internal 前置条件：CPUID.1:ECX 的 OSXSAVE 位已确认——xgetbv 指令
         *           只在操作系统启用 xsave 后才可安全执行。MSVC 分支用
         *           `<intrin.h>` 的 _xgetbv 内建；GCC/Clang 分支用内联汇编
         *           （编译器族的 xgetbv 内建要求 TU 开 -mxsave，探测 TU 是
         *           全工程统一指令集的模块单元，不开该开关）。
         */
        [[nodiscard]]
        inline auto read_xcr0() -> std::uint64_t
        {
#if defined(_MSC_VER)
            return static_cast<std::uint64_t>(_xgetbv(0));
#else
            std::uint32_t low = 0;
            std::uint32_t high = 0;
            asm volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
            return (static_cast<std::uint64_t>(high) << 32)
                   | static_cast<std::uint64_t>(low);
#endif
        }
#endif // defined(CG_CPUID_X86)

    } // namespace detail

    /**
     * @brief x86 批量位运算的能力快照（默认指令集之外的可用档）。
     *
     * @internal 只报告 CPU 与操作系统双重确认过的档位；任何一环存疑都
     *           报 false（宁漏勿猜：误报会让旧机器在执行向量指令时收到
     *           非法指令异常）。avx2 = CPUID.7:EBX 位 5 且 XCR0 的 XMM 与
     *           YMM 状态位都已由操作系统启用；avx512 在 avx2 之上再加
     *           CPUID.7:EBX 的 AVX512F/VL/BW/DQ 位（覆盖向量档翻译单元在
     *           其指令集开关下可能生成的常用子集，含尾部标量循环被自动
     *           向量化的形态）与 XCR0 的 opmask、ZMM_Hi256、Hi16_ZMM 状态
     *           位。非 x86 家族恒双 false，分派侧因此固定在标量档。
     */
    struct CpuBitOpsCaps
    {
        bool avx2 = false;
        bool avx512 = false;
    };

    /**
     * @brief 探测本机批量位运算档位（每次调用现探，无缓存）。
     *
     * 调用方（cg.analysis.propagate 的档位分派）以函数内静态量把探测
     * 结果固定成进程内一次；本函数自身保持无状态，便于测试与诊断
     * 独立复探。
     */
    [[nodiscard]]
    inline CpuBitOpsCaps cpu_bitops_caps()
    {
        CpuBitOpsCaps caps;
#if defined(CG_CPUID_X86)
        std::uint32_t feature1[4] = {0, 0, 0, 0};
        detail::cpuid_regs(1, 0, feature1);
        // CPUID.1:ECX 位 27 = OSXSAVE（OS 已启用 xsave 及扩展状态管理）。
        if ((feature1[2] & (1u << 27)) == 0)
        {
            return caps;
        }
        const std::uint64_t xcr0 = detail::read_xcr0();
        // 位 1 = XMM、位 2 = YMM：两者齐备才允许执行任何 256 位向量指令。
        if ((xcr0 & 0x6) != 0x6)
        {
            return caps;
        }
        std::uint32_t feature7[4] = {0, 0, 0, 0};
        detail::cpuid_regs(7, 0, feature7);
        const std::uint32_t ebx = feature7[1];
        caps.avx2 = (ebx & (1u << 5)) != 0;
        // 位 5 = opmask、位 6 = ZMM_Hi256、位 7 = Hi16_ZMM。
        const bool zmm_state = (xcr0 & 0xE0) == 0xE0;
        caps.avx512 = caps.avx2 && zmm_state && (ebx & (1u << 16)) != 0
                      &&                         // AVX512F
                      (ebx & (1u << 31)) != 0 && // AVX512VL
                      (ebx & (1u << 30)) != 0 && // AVX512BW
                      (ebx & (1u << 17)) != 0;   // AVX512DQ
#endif
        return caps;
    }

} // namespace cg::util::platform
