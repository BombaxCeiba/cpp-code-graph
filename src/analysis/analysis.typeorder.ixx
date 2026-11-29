/**
 * @module cg.analysis.typeorder
 *
 * @brief 传播内存里的本轮类型表与按名次截断。类型集在内存里是类型编号
 *        数组：编号是类型键文本在字符串表里的编号（按入库先后分配，稳定
 *        不变），数组按编号升序。截断规则是"一个槽最多传若干个类型，留
 *        文本字典序名次靠前的"，所以每轮把本轮出现的类型键按文本排一遍
 *        得到名次。名次只在内存里活一轮，不进数据库，也不进任何缓存。
 *
 * @internal 本单元不碰数据库：编号与文本由调用方成对交进来，所以截断
 *           规则可以单独做对抗性测试。
 */
export module cg.analysis.typeorder;

import std;
import cg.util;
import cg.db.typeset;

export namespace cg::analysis::typeorder
{

    using cg::db::TypeId;

    /**
     * @brief 名次表里"没有登记过"的编号的名次：排在一切已登记类型之后。
     *
     * @internal 截断时遇到没登记的编号，它会最先被丢掉——宁可少留一个
     *           来路不明的类型，也不让它挤掉已知类型。
     */
    inline constexpr std::int32_t unranked =
        std::numeric_limits<std::int32_t>::max();

    /**
     * @brief 本轮类型表：类型编号与类型键文本的双向对照，外加名次表。
     *
     * @internal 空类型串的编号是 0，构造时就登记好（文本为空串）。登记
     *           阶段只增不改；seal 之后名次表可用，名次是"按文本字典序
     *           排好的位次"，空串的名次是 0。
     */
    class TypeOrder
    {
    public:
        TypeOrder() { add(cg::db::empty_type_id, std::string_view{}); }

        /** @brief 登记一个本轮出现的类型；重复登记同一对是空操作。 */
        void add(TypeId id, std::string_view text)
        {
            const auto [it, fresh] =
                text_of_id_.try_emplace(id, std::string{text});
            if (fresh)
            {
                // 键指向上面那份文本；哈希表的节点不搬移，视图长期有效。
                id_of_text_.emplace(std::string_view{it->second}, id);
            }
        }

        /**
         * @brief 建名次表（登记结束后调用一次；重复调用结果相同）。
         *
         * @internal 两个平行数组：按编号升序的编号数组，以及与它对齐的
         *           名次数组。查名次走二分，体积只与本轮类型数相关。
         */
        void seal()
        {
            std::vector<std::pair<std::string_view, TypeId>> ranked;
            ranked.reserve(text_of_id_.size());
            for (const auto& [id, text] : text_of_id_)
            {
                ranked.emplace_back(std::string_view{text}, id);
            }
            std::ranges::sort(ranked);
            by_text_.clear();
            by_text_.reserve(ranked.size());
            for (const auto& [text, id] : ranked)
            {
                by_text_.push_back(id);
            }
            by_id_ = by_text_;
            std::ranges::sort(by_id_);
            rank_at_.resize(by_id_.size());
            for (std::size_t rank = 0; rank < by_text_.size(); ++rank)
            {
                const auto pos =
                    std::ranges::lower_bound(by_id_, by_text_[rank]);
                rank_at_[static_cast<std::size_t>(pos - by_id_.begin())] =
                    static_cast<std::int32_t>(rank);
            }
        }

        /** @brief 本轮是否登记过这个编号。 */
        [[nodiscard]]
        auto has(TypeId id) const -> bool
        {
            return text_of_id_.contains(id);
        }

        /** @brief 编号对应的类型键文本（没登记过时是空串）。 */
        [[nodiscard]]
        auto text_of(TypeId id) const -> std::string_view
        {
            const auto it = text_of_id_.find(id);
            return it == text_of_id_.end() ? std::string_view{}
                                           : std::string_view{it->second};
        }

        /** @brief 类型键文本对应的编号（没登记过时无值）。 */
        [[nodiscard]]
        auto id_of(std::string_view text) const -> std::optional<TypeId>
        {
            const auto it = id_of_text_.find(text);
            if (it == id_of_text_.end())
            {
                return std::nullopt;
            }
            return it->second;
        }

        /**
         * @brief 编号的字典序名次。
         *
         * @internal 没登记过的编号是 unranked；seal 之前一律 unranked。
         */
        [[nodiscard]]
        auto rank_of(TypeId id) const -> std::int32_t
        {
            const auto pos = std::ranges::lower_bound(by_id_, id);
            if (pos == by_id_.end() || *pos != id)
            {
                return unranked;
            }
            return rank_at_[static_cast<std::size_t>(pos - by_id_.begin())];
        }

        /**
         * @brief 一组编号的类型键文本，按文本字典序排好（对外文本形态）。
         */
        [[nodiscard]]
        auto texts_sorted(std::span<const TypeId> ids) const
            -> std::vector<std::string>
        {
            std::vector<std::string> out;
            out.reserve(ids.size());
            for (const TypeId id : ids)
            {
                out.emplace_back(text_of(id));
            }
            std::ranges::sort(out);
            return out;
        }

    private:
        std::unordered_map<TypeId, std::string> text_of_id_;
        cg::util::StringViewMap<TypeId>         id_of_text_;
        /** @brief seal 之前为空；seal 之后按编号升序。 */
        std::vector<TypeId> by_id_;
        /** @brief seal 之前为空；seal 之后按名次升序。 */
        std::vector<TypeId> by_text_;
        /** @brief 与 by_id_ 对齐的名次。 */
        std::vector<std::int32_t> rank_at_;
    };

    /**
     * @brief 按名次截断：留下名次最小的 max_count 个编号，按编号升序交
     *        回；其余丢弃。
     *
     * @internal 与"按文本排好取前 max_count 个"留下的集合相同。元素个数
     *           不超过上限时原样拷贝一份。
     */
    [[nodiscard]]
    inline auto truncate_by_rank(
        const TypeOrder&        order,
        std::span<const TypeId> ids,
        std::size_t             max_count) -> std::vector<TypeId>
    {
        if (ids.size() <= max_count)
        {
            return {ids.begin(), ids.end()};
        }
        std::vector<std::pair<std::int32_t, TypeId>> keyed;
        keyed.reserve(ids.size());
        for (const TypeId id : ids)
        {
            keyed.emplace_back(order.rank_of(id), id);
        }
        std::ranges::nth_element(
            keyed,
            keyed.begin() + static_cast<std::ptrdiff_t>(max_count));
        std::vector<TypeId> out;
        out.reserve(max_count);
        for (std::size_t i = 0; i < max_count; ++i)
        {
            out.push_back(keyed[i].second);
        }
        std::ranges::sort(out);
        return out;
    }

} // namespace cg::analysis::typeorder
