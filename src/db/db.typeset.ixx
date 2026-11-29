/**
 * @module cg.db.typeset
 *
 * @brief 槽终态表与线索表类型集列的编解码。类型集在库里不存文本，存
 *        "类型编号数组"的字节块：每个元素是 4 字节的有符号整数、小端、按
 *        编号升序、去重，空集是长度为 0 的字节块。本单元只做编号数组、
 *        字节块、文本形态三者之间的纯转换，不碰数据库；编号来自字符串
 *        表，驻留与反查在图存储单元里。
 */
export module cg.db.typeset;

import std;
import cg.util.json;

export namespace cg::db
{

    /** @brief 类型编号：类型键文本在字符串表里的编号，收窄成 32 位。 */
    using TypeId = std::int32_t;

    /**
     * @brief 空类型串的编号：字符串表的编号从 1 起，0 永远不是合法编号，
     *        所以用 0 表示空类型串。
     *
     * @internal 空串不写进字节块；传播里空串照旧参与计数与截断名额
     *           （空串的字典序名次最小）。
     */
    inline constexpr TypeId empty_type_id = 0;

    /** @brief 类型集字节块的拥有型容器（语句参数与行载荷共用）。 */
    using TypeSetBytes = std::vector<std::uint8_t>;

} // namespace cg::db

namespace cg::db::detail
{

    /** @brief 从字节块的下标 pos 处读出 4 字节小端编号。 */
    [[nodiscard]]
    inline auto get_type_id(
        std::span<const std::uint8_t> bytes,
        std::size_t                   pos) -> TypeId
    {
        const std::uint32_t bits = std::uint32_t{bytes[pos]}
                                   | std::uint32_t{bytes[pos + 1]} << 8
                                   | std::uint32_t{bytes[pos + 2]} << 16
                                   | std::uint32_t{bytes[pos + 3]} << 24;
        return static_cast<TypeId>(bits);
    }

    /**
     * @brief 编号数组是否已经是规范形：严格升序。
     *
     * @internal 严格升序意味着既排好序又没有重复。
     */
    [[nodiscard]]
    inline auto is_canonical(std::span<const TypeId> ids) -> bool
    {
        return std::ranges::is_sorted(ids)
               && std::ranges::adjacent_find(ids) == ids.end();
    }

    /** @brief 按给定顺序把编号数组逐个写成 4 字节小端。 */
    [[nodiscard]]
    inline auto write_type_ids(std::span<const TypeId> ids) -> TypeSetBytes
    {
        TypeSetBytes bytes;
        bytes.reserve(ids.size() * sizeof(TypeId));
        for (const TypeId id : ids)
        {
            const std::uint32_t bits = static_cast<std::uint32_t>(id);
            bytes.push_back(static_cast<std::uint8_t>(bits & 0xffu));
            bytes.push_back(static_cast<std::uint8_t>((bits >> 8) & 0xffu));
            bytes.push_back(static_cast<std::uint8_t>((bits >> 16) & 0xffu));
            bytes.push_back(static_cast<std::uint8_t>((bits >> 24) & 0xffu));
        }
        return bytes;
    }

} // namespace cg::db::detail

export namespace cg::db
{

    /**
     * @brief 把类型编号数组编码成字节块：先按编号升序排好、去重，再逐个
     *        写成 4 字节小端整数。
     *
     * @internal 已经严格升序的数组原样编码，不重排。排序加去重让同一个
     *           类型集只有一种字节块，两个类型集是否相同可以靠比较字节
     *           块判断。
     */
    [[nodiscard]]
    inline auto encode_type_set(std::span<const TypeId> ids) -> TypeSetBytes
    {
        if (detail::is_canonical(ids))
        {
            return detail::write_type_ids(ids);
        }
        std::vector<TypeId> sorted(ids.begin(), ids.end());
        std::ranges::sort(sorted);
        sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
        return detail::write_type_ids(sorted);
    }

    /**
     * @brief 把字节块解码成类型编号数组（升序、去重后的原样）。
     *
     * @internal 字节块只有本程序的编码器会写：长度不是 4 的倍数说明库坏
     *           了，直接抛异常，不悄悄吞掉。
     */
    [[nodiscard]]
    inline auto decode_type_set(std::span<const std::uint8_t> bytes)
        -> std::vector<TypeId>
    {
        if (bytes.size() % sizeof(TypeId) != 0)
        {
            throw std::runtime_error(
                std::format(
                    "cg.db: type set blob of {} bytes is not a run of "
                    "4-byte type ids",
                    bytes.size()));
        }
        std::vector<TypeId> out;
        out.reserve(bytes.size() / sizeof(TypeId));
        for (std::size_t pos = 0; pos < bytes.size(); pos += sizeof(TypeId))
        {
            out.push_back(detail::get_type_id(bytes, pos));
        }
        return out;
    }

    /**
     * @brief 类型集的文本形态：类型键按文本字典序排好，拼成 JSON 数组
     *        文本，与传播管线物化类型集的写法一致（字符串转义由 JSON
     *        门面保证）。
     *
     * @internal 顺序任意的一组键进来，出去只有一种文本：同样的键集不论
     *           先后，文本逐字节相同。
     */
    [[nodiscard]]
    inline auto type_set_json(std::span<const std::string_view> type_keys)
        -> std::string
    {
        std::vector<std::string_view> sorted(
            type_keys.begin(),
            type_keys.end());
        std::ranges::sort(sorted);
        cg::util::json::Array arr;
        for (const std::string_view key : sorted)
        {
            arr.add(key);
        }
        return cg::util::json::stringify(std::move(arr));
    }

} // namespace cg::db
