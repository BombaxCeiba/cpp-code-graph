/**
 * @module cg.analysis.propagate.symbits
 *
 * @brief 批量位运算：本进程的位运算档位探测、按位或原语的函数指针、
 *        64 字节对齐的分配器与符号编号上的稠密位图。
 *
 * @internal 三档内核的声明在经典头 symbits.kernels.h 里（三个经典
 *           翻译单元与测试也在全局模块片段包含它），所以本单元带
 *           全局模块片段；宏 assert 只能在全局模块片段引入。
 */
module;
#include <cassert> // assert 是宏，import std 不透传宏，须在全局模块片段引入

#include "symbits.kernels.h"

export module cg.analysis.propagate.symbits;

import std;
import cg.util.platform;

export namespace cg::analysis
{

    namespace propagate_detail
    {

        /** @brief 探测本进程的批量位运算档位（CPUID 与 XCR0 双重确认，
         *        非 x86 恒标量）；每次调用都探测，进程内只探测一次由
         *        bits_active_tier 的函数内静态量保证。 */
        [[nodiscard]]
        inline BitsTier probe_bits_tier()
        {
            const cg::util::platform::CpuBitOpsCaps caps =
                cg::util::platform::cpu_bitops_caps();
            if (caps.avx512)
            {
                return BitsTier::Avx512;
            }
            if (caps.avx2)
            {
                return BitsTier::Avx2;
            }
            return BitsTier::Scalar;
        }

        /**
         * @brief 本进程的批量位运算档位（首次调用探测一次，此后固定）。
         *
         * @internal 探测在平台守卫模块 cg.util.platform（CPUID 与 XCR0 双重
         *           确认，非 x86 恒标量）；此处用函数内静态量把探测收敛成
         *           进程内一次。档位选择与输入数据无关，函数指针在
         *           bits_or_words 里同理一次定型——热路径每次只做一次指针
         *           读取，探测成本不进循环。
         */
        [[nodiscard]]
        inline BitsTier bits_active_tier()
        {
            static const BitsTier tier = probe_bits_tier();
            return tier;
        }

        /** @brief 按当前档位选出按位或原语函数（标量/AVX2/AVX-512 三档
         *        之一）。 */
        [[nodiscard]]
        inline OrWordsFn select_or_words()
        {
            switch (bits_active_tier())
            {
            case BitsTier::Avx512:
                return &or_words_avx512;
            case BitsTier::Avx2:
                return &or_words_avx2;
            case BitsTier::Scalar:
                break;
            }
            return &or_words_scalar;
        }

        /**
         * @brief 按位或原语在本进程的固定函数指针（标量/AVX2/AVX-512 三档
         *        之一，探测一次后不变）。
         *
         * @internal 三档语义逐位相同（等价测试逐字比对），档位差异对任何
         *           消费方不可观测；向量档翻译单元整体以本档指令集编译，
         *           详见 symbits.kernels.h 的分 TU 说明。
         */
        [[nodiscard]]
        inline OrWordsFn bits_or_words()
        {
            static const OrWordsFn fn = select_or_words();
            return fn;
        }

        /**
         * @brief SymBits 位图存储的分配器：64 字节对齐的 word 数组。
         *
         * @internal 向量档内核的主循环以对齐版指令（vmovdqa/vmovdqa64 一族）
         *           整块读写 SymBits 存储，基址必须真对齐：64 字节覆盖
         *           AVX-512 的 512 位整块（AVX2 的 256 位由 64 整除自动
         *           满足），非对齐地址走对齐版指令是硬件异常。实现走
         *           C++17 带对齐的 operator new/delete（std::align_val_t
         *           重载，与未对齐版本严格配对），MSVC 与 clang64 libc++
         *           双工具链同源码可用。allocate 内的对齐断言是存储契约
         *           的守卫：将来改动存储/分配路径破坏对齐时调试构建
         *           第一时间失败，而不是等向量内核在运行期崩。
         */
        template <typename T>
        struct AlignedWordAllocator
        {
            using value_type = T;

            constexpr AlignedWordAllocator() noexcept = default;
            template <typename U>
            constexpr AlignedWordAllocator(
                const AlignedWordAllocator<U>&) noexcept
            {
            }

            [[nodiscard]]
            T* allocate(std::size_t n)
            {
                if (n > static_cast<std::size_t>(-1) / sizeof(T))
                {
                    throw std::bad_array_new_length{};
                }
                T* p = static_cast<T*>(
                    ::operator new(n * sizeof(T), std::align_val_t{64}));
                assert(reinterpret_cast<std::uintptr_t>(p) % 64 == 0);
                return p;
            }

            void deallocate(T* p, std::size_t) noexcept
            {
                ::operator delete(p, std::align_val_t{64});
            }

            template <typename U>
            bool operator==(const AlignedWordAllocator<U>&) const noexcept
            {
                return true;
            }
        };

        /** @brief SymBits 的存储形态：64 字节对齐分配的 word 数组（对齐
         *         契约与断言守卫见 AlignedWordAllocator）。 */
        using AlignedWords =
            std::vector<std::uint64_t, AlignedWordAllocator<std::uint64_t>>;

        /**
         * @brief 符号 id 域上的稠密位图（word 数组，整数位运算）。
         *
         * @internal 位域是符号 id（全库唯一、上界有限：按参考语料规模 76,285
         * 符号 约 9.5KB/图，千级图合计 ~10MB 量级）。set 惰性增长；test 在
         *           已置位域之外恒 false；each_set 按 id 升序回调（word 内低位
         *           扫描天然升序，消费面的物化顺序因此确定）。批量并集
         *           （or_with）经 bits_or_words 的三档分派执行：标量基线与
         *           AVX2/AVX-512 向量档逐位同语义，档位对结果零影响。
         */
        struct SymBits
        {
            /** @brief 位图存储（64 字节对齐分配，对齐版向量内核的整块
             *         读写前提；契约见 AlignedWordAllocator）。 */
            AlignedWords words;

            /** @brief 置位（惰性增长到位所在 word）。 */
            void set(std::int64_t id)
            {
                const std::size_t w = static_cast<std::size_t>(id) / 64;
                if (words.size() <= w)
                {
                    words.resize(w + 1, 0);
                }
                words[w] |= 1ULL << (static_cast<unsigned>(id) % 64);
            }

            /** @brief 成员资格测试（未增长到的 word 恒 false）。 */
            [[nodiscard]]
            bool test(std::int64_t id) const
            {
                const std::size_t w = static_cast<std::size_t>(id) / 64;
                return w < words.size()
                       && (words[w]
                           & (1ULL << (static_cast<unsigned>(id) % 64)))
                              != 0;
            }

            /**
             * @brief 就地按位或（增长到对方的域宽）。
             *
             * @internal word 级循环经三档分派的原语执行；本机不支持向量档时
             *           分派即标量，行为与逐 word 循环逐位一致。
             */
            void or_with(const SymBits& other)
            {
                if (words.size() < other.words.size())
                {
                    words.resize(other.words.size(), 0);
                }
                if (other.words.empty())
                {
                    return;
                }
                bits_or_words()(
                    words.data(),
                    other.words.data(),
                    other.words.size());
            }

            /**
             * @brief 依 id 升序对每个置位 id 调用 fn（word 内逐低位清位扫描）。
             */
            template <typename F>
            void each_set(F&& fn) const
            {
                for (std::size_t i = 0; i < words.size(); ++i)
                {
                    std::uint64_t w = words[i];
                    while (w != 0)
                    {
                        const int b = std::countr_zero(w);
                        fn(static_cast<std::int64_t>(
                            i * 64 + static_cast<std::size_t>(b)));
                        w &= w - 1;
                    }
                }
            }
        };
    } // namespace propagate_detail

} // namespace cg::analysis
