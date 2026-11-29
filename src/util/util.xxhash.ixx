module;
#include <xxhash.h> // 第三方头文件，仅限全局模块片段

/**
 * @module cg.util.xxhash
 *
 * @brief xxHash 正式库之上的唯一门面：一次算完的 64 位与 128 位函数（种
 *        子为零；64 位函数另有一个直接收文本的重载），外加一个带种子的
 *        64 位函数只给快照整体哈希用。
 *
 * @internal
 * xxhash.h 在默认配置下是纯声明（实现段由编译宏打开，只在 xxhash.c 里），
 * 只出现在本单元的全局模块片段；库函数与库类型对导入方不可见，导入方只经
 * 本单元触达。库以静态库链接，头文件路径经目标公开。查表用的哈希不依赖
 * 种子：对外不带种子的两个函数覆盖全部查表用途，种子为零时调用最省；带
 * 种子的那一个只给"摘要要随外部参数一起变"的文件整体哈希用。库的流式
 * 接口不用：小输入的每次喂入只是把字节拷进状态对象，计算推迟到取结果时
 * 做一次，多出来的复位与逐次调用比计算本身还贵。多个字段组成的键，字符
 * 串字段各调一次本函数，整数字段原样，再用 mix_hash 合并。
 */
export module cg.util.xxhash;

import std;

export namespace cg::util::xxhash
{

    /** @brief 128 位摘要：低 64 位与高 64 位。 */
    struct Xxh128
    {
        std::uint64_t low = 0;
        std::uint64_t high = 0;

        bool operator==(const Xxh128&) const = default;
    };

    /** @brief 一次算完：xxh3，64 位，种子为零。 */
    [[nodiscard]]
    inline auto hash64(std::span<const std::byte> bytes) noexcept
        -> std::uint64_t
    {
        return XXH3_64bits(bytes.data(), bytes.size());
    }

    /**
     * @brief 一次算完：对文本的字节做 xxh3，64 位，种子为零。
     *
     * 哈希表里直接当哈希值用的入口：入参是文本，结果是哈希值类型。要对
     * 一段字节（整型数组、文件内容）算哈希时用上面收字节跨度的重载。
     */
    [[nodiscard]]
    inline auto hash64(std::string_view text) noexcept -> std::size_t
    {
        return static_cast<std::size_t>(XXH3_64bits(text.data(), text.size()));
    }

    /** @brief 一次算完：xxh3，128 位，种子为零。 */
    [[nodiscard]]
    inline auto hash128(std::span<const std::byte> bytes) noexcept -> Xxh128
    {
        const XXH128_hash_t hash = XXH3_128bits(bytes.data(), bytes.size());
        return Xxh128{.low = hash.low64, .high = hash.high64};
    }

    /**
     * @brief 一次算完：xxh3，64 位，带种子。
     *
     * @internal 只给"摘要必须随某个外部参数一起变"的场合用（快照文件
     *           的整体哈希随程序身份串变）；查表的键哈希一律用种子为零
     *           的版本，两者不混用。
     */
    [[nodiscard]]
    inline auto hash64_seeded(
        std::span<const std::byte> bytes,
        std::uint64_t              seed) noexcept -> std::uint64_t
    {
        return XXH3_64bits_withSeed(bytes.data(), bytes.size(), seed);
    }

} // namespace cg::util::xxhash
