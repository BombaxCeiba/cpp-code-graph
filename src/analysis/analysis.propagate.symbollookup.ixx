/**
 * @module cg.analysis.propagate.symbollookup
 *
 * @brief 数据库符号之上的分层解析索引：按编号、唯一键、名字查符号行，
 *        以及方法引用的三层级联解析。
 *
 * @internal 类 SymbolLookup 由 run 构造一次，上下文借引用持有；判据
 *           与图构建的索引期解析同款。
 */
export module cg.analysis.propagate.symbollookup;

import std;
import cg.util;
import cg.db;
import cg.analysis.model;

export namespace cg::analysis
{

    namespace propagate_detail
    {

        /** @brief 数据库符号之上的分层解析（1.0/0.7/0.4 三档与 graph.build
         * 索引期解析同判据，0.7 档的 ns 尾匹配共用
         * cg::analysis::ns_tail_match 单一实现）。 */
        class SymbolLookup
        {
        public:
            explicit SymbolLookup(const std::vector<cg::db::IndexRow>& rows)
            {
                by_id_.reserve(rows.size());
                by_key_.reserve(rows.size());
                for (const cg::db::IndexRow& row : rows)
                {
                    by_id_.emplace(row.id, &row);
                    by_key_.emplace(row.unique_key, row.id);
                    by_name_[row.name].push_back(&row);
                }
            }

            [[nodiscard]]
            auto key_of(std::int64_t id) const -> std::string
            {
                const auto it = by_id_.find(id);
                return it == by_id_.end() ? std::string{}
                                          : it->second->unique_key;
            }

            /**
             * @brief 符号唯一键的文本视图，直接指向符号投影行内的串。
             *
             * @internal 投影整轮都在且不搬移，视图零拷贝且全程有效；未知
             *           id 给空视图。槽的属主键文本一律经它取，不落堆。
             */
            [[nodiscard]]
            auto key_view_of(std::int64_t id) const -> std::string_view
            {
                const auto it = by_id_.find(id);
                return it == by_id_.end()
                           ? std::string_view{}
                           : std::string_view{it->second->unique_key};
            }

            /** @brief 符号唯一键的字符串表编号（稳定身份；未知 id 返回
             *          0）。 */
            [[nodiscard]]
            auto key_id_of(std::int64_t id) const -> cg::db::StrId
            {
                const auto it = by_id_.find(id);
                return it == by_id_.end() ? 0 : it->second->key_id;
            }

            /** @brief 符号所在文件（增量脏集判定；未知 id 返回 nullopt）。 */
            [[nodiscard]]
            auto file_of(std::int64_t id) const -> std::optional<cg::db::FileId>
            {
                const auto it = by_id_.find(id);
                if (it == by_id_.end())
                {
                    return std::nullopt;
                }
                return it->second->file_id;
            }

            [[nodiscard]]
            auto owner_key_of(std::int64_t id) const -> std::string
            {
                const auto it = by_id_.find(id);
                if (it == by_id_.end() || !it->second->parent_id.has_value())
                {
                    return {};
                }
                return key_of(*it->second->parent_id);
            }

            [[nodiscard]]
            auto by_key(std::string_view key) const
                -> std::optional<std::int64_t>
            {
                const auto it = by_key_.find(key);
                if (it == by_key_.end())
                {
                    return std::nullopt;
                }
                return it->second;
            }

            /**
             * @brief 符号是否带采集期 is_template 位（未知 id 恒 false）。
             *
             * @internal 出参壳（AcmeOutPtr 等）的声明静态类型是模板记录本
             *           身——模板记录不是出参位的语义类型面（语义面是模板
             *           实参），消费方据此放弃模板静态面的裁剪证明。
             */
            [[nodiscard]]
            bool is_template_symbol(std::int64_t id) const
            {
                const auto it = by_id_.find(id);
                return it != by_id_.end()
                       && (it->second->flags & cg::db::sym_flags::is_template)
                              != 0;
            }

            /**
             * @brief 符号是否带采集期 is_pure_virtual 位（未知 id 恒
             *        false）。
             *
             * @internal 纯虚声明的形参数据行照常发射（静态披露面），但
             *           声明无函数体——实参→形参流投进声明形参槽是传播
             *           死胡同（体内站点才消费形参槽，声明无体内站点）。
             *           直连目标与虚族扇投目标都必须把纯虚声明槽排除，
             *           虚调用解析到纯虚声明时直连判定视同失败、改走族
             *           扇投。
             */
            [[nodiscard]]
            bool is_pure_virtual_symbol(std::int64_t id) const
            {
                const auto it = by_id_.find(id);
                return it != by_id_.end()
                       && (it->second->flags
                           & cg::db::sym_flags::is_pure_virtual)
                              != 0;
            }

            /**
             * @brief 三层级联：名字+父+命名空间+签名（1.0）、名字+父+命名空间
             *        尾（0.7）、项目内裸名唯一/唯一主模板（0.4）。
             */
            [[nodiscard]]
            auto resolve(const MethodRef& meta, Confidence& conf) const
                -> std::optional<std::int64_t>
            {
                const auto it = by_name_.find(meta.name);
                if (it == by_name_.end())
                {
                    return std::nullopt;
                }
                for (const cg::db::IndexRow* e : it->second)
                {
                    if (!function_like(e->kind) || e->parent != meta.parent
                        || e->ns != meta.ns || e->sig_hash != meta.sig_hash
                        || (e->flags & cg::db::sym_flags::is_const) != 0
                               != meta.const_method)
                    {
                        continue;
                    }
                    conf = Confidence::High;
                    return e->id;
                }
                for (const cg::db::IndexRow* e : it->second)
                {
                    if (!function_like(e->kind) || e->parent != meta.parent
                        || !ns_tail_match(e->ns, meta.ns))
                    {
                        continue;
                    }
                    conf = Confidence::Medium;
                    return e->id;
                }
                std::optional<std::int64_t> only;
                std::size_t                 hits = 0;
                for (const cg::db::IndexRow* e : it->second)
                {
                    if (!function_like(e->kind))
                    {
                        continue;
                    }
                    ++hits;
                    if (hits == 1)
                    {
                        only = e->id;
                    }
                    if (hits > 8)
                    {
                        break;
                    }
                }
                if (hits == 1)
                {
                    conf = Confidence::Low;
                    return only;
                }
                return std::nullopt;
            }

        private:
            /** @brief 符号种类是否函数样（函数、方法、构造、析构）。 */
            [[nodiscard]]
            static bool function_like(cg::db::SymbolKind k)
            {
                return k == cg::db::SymbolKind::Function
                       || k == cg::db::SymbolKind::Method
                       || k == cg::db::SymbolKind::Constructor
                       || k == cg::db::SymbolKind::Destructor;
            }

            std::unordered_map<std::int64_t, const cg::db::IndexRow*> by_id_;
            // 透明哈希：by_key(string_view) 的热路径直查免临时键拷贝。
            cg::util::StringMap<std::int64_t>                         by_key_;
            cg::util::StringMap<std::vector<const cg::db::IndexRow*>> by_name_;
        };
    } // namespace propagate_detail

} // namespace cg::analysis
