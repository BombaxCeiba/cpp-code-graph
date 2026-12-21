/**
 * @module cg.graph.symledger
 *
 * @brief 符号与仲裁账目域（值语义域对象）：确死集与暂退集两种判死类型、
 *        symbols 表之上的内存解析索引、未解析名观测与 heal 清票受影响集。
 *
 * @internal cg.graph.build 以值成员嵌入并再导出本单元。
 */

export module cg.graph.symledger;

import std;
import cg.util;
import cg.db.schema;
import cg.db.store;
import cg.db.query.stats;
import cg.db.query.dumpkeys;
import cg.extract.model;
import cg.analysis.model;

export namespace cg::graph
{
    namespace detail
    {
        /**
         * @brief 判死规则认可的投票条目清单：本批成功条目，加上本运行必然
         *        撤票的条目与文件。
         *
         * @internal 条目身份是（主文件编号，命令摘要）这对值，与贡献表
         *           的行同构；三份名单都不含“本批失败、本批跳过重试”且未
         *           全败撤票的条目——它们的旧票按增量契约默认有效。
         */
        struct CertainVoters
        {
            /** @brief 本批成功条目（排序去重，供二分）：提交段差集撤票。 */
            std::vector<std::pair<cg::db::FileId, std::string>> ok_entries;
            /**
             * @brief 编译命令摘要退役或盘缺留下的条目（指向计划层已算好的
             *        排序去重清单）：指纹结算时整条目撤票。
             */
            std::span<const std::pair<cg::db::FileId, std::string>>
                retired_entries;
            /**
             * @brief 必然整文件撤票的文件编号（抹除文件、盘缺主文件、全败
             *        且本批无载荷的文件）：提交段整文件撤票。
             */
            std::unordered_set<cg::db::FileId> retracted_files;

            /** @brief 一条投票条目是否必然在本批重新判定或撤票。 */
            [[nodiscard]]
            auto contains(const std::pair<cg::db::FileId, std::string>& voter)
                const -> bool
            {
                return retracted_files.contains(voter.first)
                       || std::binary_search(
                           ok_entries.begin(),
                           ok_entries.end(),
                           voter)
                       || std::binary_search(
                           retired_entries.begin(),
                           retired_entries.end(),
                           voter);
            }
        };

        /**
         * @brief 确死集：经唯一判死规则确认“本批之后没有任何活着的投票者”
         *        的符号集合。
         *
         * @internal 没有公开的插入接口，只能由 reconcile 产生。删除名单只接
         *           受本类型，杜绝近似集合混入删除路径。
         */
        class CertainDeadSymbols
        {
        public:
            /**
             * @brief 唯一判死规则：对账域内一个本批没人交出来的符号行，当且
             *        仅当给它投过票的每一条条目要么是本批成功的条目、要么是
             *        本运行必然撤票的条目时，才收入确死集。
             *
             * @tparam FreshHas 判定 (FileId, const std::string&) 是否在本批
             *         新提取并集里的谓词。
             *
             * @internal 不再按文件是否在重写集分两档：顺着包含关系进入重写
             *           集的文件、多条目主文件、以及本运行必然撤票的文件都走
             *           这一条规则。只要存在任一条既不在本批成功名单也不在必
             *           然撤票名单的投票条目，该条目就没有重新提取、仍可能保
             *           留该行，缺席不构成死亡证据，行留给票数通道判定。
             */
            template <typename FreshHas>
            [[nodiscard]]
            static auto reconcile(
                cg::db::GraphStore&             store,
                std::span<const cg::db::FileId> reconcile_files,
                FreshHas&&                      fresh_has,
                const CertainVoters&            certain) -> CertainDeadSymbols
            {
                std::unordered_set<cg::db::SymId> dead;
                for (const cg::db::FileId f : reconcile_files)
                {
                    for (const cg::db::FileSymbolKey& k :
                         cg::db::file_symbol_keys(store, f))
                    {
                        if (fresh_has(f, store.str_of(k.key)))
                        {
                            continue;
                        }
                        if (!voters_all_certain(store, k.id, certain))
                        {
                            continue;
                        }
                        dead.insert(k.id);
                    }
                }
                return CertainDeadSymbols{std::move(dead)};
            }

            [[nodiscard]]
            auto contains(cg::db::SymId id) const -> bool
            {
                return ids_.contains(id);
            }

            [[nodiscard]]
            auto size() const -> std::size_t
            {
                return ids_.size();
            }

            [[nodiscard]]
            auto begin() const
            {
                return ids_.begin();
            }

            [[nodiscard]]
            auto end() const
            {
                return ids_.end();
            }

        private:
            explicit CertainDeadSymbols(std::unordered_set<cg::db::SymId> ids)
                : ids_(std::move(ids))
            {
            }

            /** @brief 符号的全部投票条目是否都在认可集合内。 */
            [[nodiscard]]
            static auto voters_all_certain(
                cg::db::GraphStore&  store,
                cg::db::SymId        id,
                const CertainVoters& certain) -> bool
            {
                for (const std::pair<cg::db::FileId, std::string>& voter :
                     store.voters_of_symbol(id))
                {
                    if (!certain.contains(voter))
                    {
                        return false;
                    }
                }
                return true;
            }

            std::unordered_set<cg::db::SymId> ids_;
        };

        /**
         * @brief 将符号集合沿父子隶属关系级联展开至不动点，并入全部后代符号。
         *
         * @param store 图数据库句柄。
         * @param ids   待扩展的种子符号集合（就地并入新增后代）。
         *
         * @internal 增量驱动：首轮以当前集合起查，其后每轮仅把上一轮新并入的
         *           子行交给 child_symbols，直至无新增。
         */
        inline void cascade_symbol_children(
            cg::db::GraphStore&                store,
            std::unordered_set<cg::db::SymId>& ids)
        {
            std::vector<cg::db::SymId> frontier(ids.begin(), ids.end());
            while (!frontier.empty())
            {
                const std::vector<cg::db::SymId> kids =
                    cg::db::child_symbols(store, frontier);
                frontier.clear();
                for (const cg::db::SymId id : kids)
                {
                    if (ids.insert(id).second)
                    {
                        frontier.push_back(id);
                    }
                }
            }
        }

        /**
         * @brief 收集指定文件的全部既有符号并沿子成员级联展开至不动点。
         *
         * @param store 图数据库句柄。
         * @param fid   待收集的文件编号。
         * @return 文件自身符号及全部后代符号的去重编号列表。
         */
        [[nodiscard]]
        inline auto file_symbols_with_children(
            cg::db::GraphStore& store,
            cg::db::FileId      fid) -> std::vector<cg::db::SymId>
        {
            if (fid == 0)
            {
                return {};
            }
            std::unordered_set<cg::db::SymId> ids;
            for (const cg::db::FileSymbolKey& k :
                 cg::db::file_symbol_keys(store, fid))
            {
                ids.insert(k.id);
            }
            cascade_symbol_children(store, ids);
            return std::vector<cg::db::SymId>(ids.begin(), ids.end());
        }

        /**
         * @brief 暂退集：本轮边解析前先从内存解析索引里跳过的符号集合，
         *        由确死集与重写集里的既有符号合并并向子成员级联得到。
         *
         * @internal 允许近似：重写集里实际存活的行会在阶段 A 重新写入时自动
         *           从 retired_ 复活；只有本轮确实不再写入的过期行继续跳过。
         *           与 CertainDeadSymbols 刻意分成两种类型，避免近似集合流向
         *           删除名单。
         */
        class ProvisionalRetireSymbols
        {
        public:
            ProvisionalRetireSymbols() = default;

            /** @brief 并入确死集的全部符号。 */
            void insert_all(const CertainDeadSymbols& dead)
            {
                ids_.insert(dead.begin(), dead.end());
            }

            /** @brief 并入一个文件的全部既有符号。 */
            void insert_file_symbols(
                cg::db::GraphStore& store,
                cg::db::FileId      fid)
            {
                if (fid == 0)
                {
                    return;
                }
                for (const cg::db::FileSymbolKey& k :
                     cg::db::file_symbol_keys(store, fid))
                {
                    ids_.insert(k.id);
                }
            }

            /** @brief 把暂退集向子成员级联至不动点。 */
            void cascade_children(cg::db::GraphStore& store)
            {
                cascade_symbol_children(store, ids_);
            }

            [[nodiscard]]
            auto begin() const
            {
                return ids_.begin();
            }

            [[nodiscard]]
            auto end() const
            {
                return ids_.end();
            }

        private:
            std::unordered_set<cg::db::SymId> ids_;
        };

        /**
         * @brief 整个 symbols 表之上的内存解析索引，在每个 TU 的阶段 A 之后
         *        增长，使后续 TU 能对早先 TU 解析（两阶段导入）。
         */
        class SymbolIndex
        {
        public:
            struct Entry
            {
                cg::db::SymId               id = 0;
                cg::db::SymbolKind          kind = cg::db::SymbolKind::Function;
                std::string                 name;
                std::string                 ns;
                std::string                 parent;
                std::optional<std::int64_t> sig_hash;
                bool                        const_method = false;
                cg::db::FileId              file_id =
                    0; // 定义所在文件（TU 域判据，见 resolve）
            };

            /** @brief resolve 的产物：符号 id 与获胜层级的置信度。 */
            struct ResolvedCallee
            {
                std::optional<cg::db::SymId> id;
                /** @brief 获胜层级（调用边恒为 1.0；其余边类可为 1.0 /
                 * 0.7）。 */
                double confidence = 1.0;
            };

            void load(cg::db::GraphStore& store)
            {
                if (loaded_)
                {
                    return;
                }
                for (const cg::db::IndexRow& row :
                     cg::db::all_symbol_index_rows(store))
                {
                    if (by_key_.contains(row.unique_key))
                    {
                        continue;
                    }
                    Entry e;
                    e.id = row.id;
                    e.kind = row.kind;
                    e.name = row.name;
                    e.ns = row.ns;
                    e.parent = row.parent;
                    e.sig_hash = row.sig_hash;
                    e.const_method =
                        (row.flags & cg::db::sym_flags::is_const) != 0;
                    e.file_id = row.file_id;
                    upsert_entry(row.unique_key, std::move(e));
                }
                loaded_ = true;
            }

            /**
             * @brief 阶段 A upsert 之后刷新一个条目（id 稳定，事实更新）。
             *
             * @internal 唯一键只在此并入 by_key_ 映射，不驻留 Entry——每个符号
             *           背一份键字符串拷贝在全库符号量级是纯白存的内存。
             */
            void upsert_entry(const std::string& key, Entry e)
            {
                retired_.erase(e.id);
                by_key_[key] = e.id;
                std::vector<Entry>& bucket = by_name_[e.name];
                for (Entry& existing : bucket)
                {
                    if (existing.id == e.id)
                    {
                        existing = std::move(e);
                        return;
                    }
                }
                bucket.push_back(std::move(e));
            }

            /**
             * @brief 标记本运行先跳过的符号（暂退集）：阶段 B 不得把新边
             *        解析到将被清除或删除的行上（全量重索引也会看到它们消失）。
             *
             * 阶段 A 重新 upsert 的 id 自动复活。
             */
            void retire(const ProvisionalRetireSymbols& provisional)
            {
                retired_.insert(provisional.begin(), provisional.end());
            }

            [[nodiscard]]
            auto by_key(const std::string& key) const
                -> std::optional<cg::db::SymId>
            {
                if (const auto it = by_key_.find(key); it != by_key_.end())
                {
                    if (!retired_.contains(it->second))
                    {
                        return it->second;
                    }
                }
                return std::nullopt;
            }

            /**
             * @brief 是否至少一个已知符号携带此裸名——让导入器区分"项目里没有
             *        此名"（外部/未知被调用者，依赖调用噪声类）与"名字存在但
             *        没有对得上的候选"。
             */
            [[nodiscard]]
            auto knows_name(const std::string& name) const -> bool
            {
                return by_name_.contains(name);
            }

            /**
             * @brief 是否至少存在一个会在 TU 域下受限的裸名——桶内（跳过
             *        retired）出现 ≥2 个互异的定义文件。调用方用它懒建
             *        TU 文件域，免得为每个 TU 白付一遍构造。
             */
            [[nodiscard]]
            auto name_spans_files(const std::string& name) const -> bool
            {
                const auto it = by_name_.find(name);
                if (it == by_name_.end() || it->second.size() < 2)
                {
                    return false;
                }
                std::optional<cg::db::FileId> seen;
                for (const Entry& e : it->second)
                {
                    if (retired_.contains(e.id))
                    {
                        continue;
                    }
                    if (!seen.has_value())
                    {
                        seen = e.file_id;
                    }
                    else if (*seen != e.file_id)
                    {
                        return true;
                    }
                }
                return false;
            }

            /**
             * @brief 解析一个延迟边目标元数据到符号 id。
             *
             * 调用边（EdgeKind::Calls）只认精确匹配（1.0），不走名字猜测；
             * 其余边类（覆写、类型别名、使用）走两级级联（1.0 / 0.7），两级都
             * 不中就是解析不到：库里叫这个名字的符号只有一个，也不是认它的
             * 依据。类型别名边的目标看得到定义时直接带精确键，只有项目内的
             * 前置声明才走到这里。
             *
             * @internal
             * 类别过滤：calls/overrides 仅函数形候选；uses 与 type_alias 的候选
             * 类别必须等于元数据里取自声明的类别（见 kind_matches）。
             * 层级：第 1 层名字 + 父类 + 命名空间 + 签名全精确（重载正确、
             * const 方法感知）；非调用边继续走第 2 层（名字 + 父类、命名空间
             * 尾部匹配）；调用边在第 1 层不中即返回空。
             *
             * TU 域（内部链接跨文件孪生过滤）：
             * - 定义：身份 = (父类, 命名空间, 签名, const)（第 1 层等价类）。
             *   同一身份在 ≥2 个文件各有定义行 = "跨 TU 孪生"。孪生候选仅在
             *   定义文件属于发射这条边的 TU（tu_scope，本 TU 符号定义文件的
             *   全集，含头）时可选；域内无候选则对调用边直接返回空、对其余
             *   边类按序降级直至不解析。孪生只在通过类别过滤的候选里找。
             */
            [[nodiscard]]
            auto resolve(
                const cg::extract::CalleeMeta&            meta,
                cg::extract::EdgeKind                     edge_kind,
                const std::unordered_set<cg::db::FileId>* tu_scope) const
                -> ResolvedCallee
            {
                const auto it = by_name_.find(meta.name);
                if (it == by_name_.end())
                {
                    return ResolvedCallee{};
                }
                const std::vector<Entry>& cands = it->second;

                for (const Entry& e : cands)
                {
                    if (retired_.contains(e.id)
                        || !kind_matches(edge_kind, e, meta)
                        || !tu_scope_eligible(
                            tu_scope,
                            edge_kind,
                            meta,
                            cands,
                            e))
                    {
                        continue;
                    }
                    if (e.parent != meta.parent || e.ns != meta.ns
                        || e.sig_hash != meta.sig_hash
                        || e.const_method != meta.const_method)
                    {
                        continue;
                    }
                    return ResolvedCallee{.id = e.id, .confidence = 1.0};
                }
                if (edge_kind == cg::extract::EdgeKind::Calls)
                {
                    return ResolvedCallee{};
                }
                for (const Entry& e : cands)
                {
                    if (retired_.contains(e.id)
                        || !kind_matches(edge_kind, e, meta)
                        || !tu_scope_eligible(
                            tu_scope,
                            edge_kind,
                            meta,
                            cands,
                            e))
                    {
                        continue;
                    }
                    if (e.parent != meta.parent
                        || !cg::analysis::ns_tail_match(e.ns, meta.ns))
                    {
                        continue;
                    }
                    return ResolvedCallee{.id = e.id, .confidence = 0.7};
                }
                return ResolvedCallee{};
            }

        private:
            bool                                    loaded_ = false;
            std::unordered_set<cg::db::SymId>       retired_;
            cg::util::StringMap<cg::db::SymId>      by_key_;
            cg::util::StringMap<std::vector<Entry>> by_name_;

            /**
             * @brief 边类别对候选符号类别的过滤。
             *
             * @internal calls/overrides 仅函数形候选。uses 与 type_alias 的
             *           目标类别取自声明（元数据的 kind 字段），候选必须
             *           与它同类别：uses 恒为记录（延迟目标的规范化遍历
             *           已剥掉 typedef），type_alias 是项目内只有前置声明
             *           的记录或枚举。同名句柄 typedef struct S S; 的别名
             *           与记录同名、同命名空间、同父类，只差类别；把别名
             *           放进候选，别名边就会连到它自己。
             */
            [[nodiscard]]
            static auto kind_matches(
                cg::extract::EdgeKind          edge_kind,
                const Entry&                   e,
                const cg::extract::CalleeMeta& meta) -> bool
            {
                switch (edge_kind)
                {
                case cg::extract::EdgeKind::Calls:
                case cg::extract::EdgeKind::Overrides:
                    return cg::db::is_callable(e.kind);
                case cg::extract::EdgeKind::TypeAlias:
                case cg::extract::EdgeKind::Uses:
                    return cg::db::symbol_kind_of(
                               static_cast<std::int64_t>(
                                   static_cast<int>(meta.kind)))
                           == e.kind;
                default:
                    return true;
                }
            }

            /**
             * @brief 孪生判据：同身份（父类/命名空间/签名/const）在别的
             *        文件另有一份可能是同一条边目标的定义。
             *
             * @internal 只看未 retire、且通过类别过滤的候选：同名句柄
             *           typedef struct S S; 的别名与记录身份逐项相同，却是
             *           两个实体，别名在别的头文件里不构成记录在别的文件
             *           另有一份定义。仅对域外候选求值（域内恒可选、
             *           tu_scope 为空时短路），最坏 O(bucket)，与各层主扫
             *           同阶。
             */
            [[nodiscard]]
            auto twin_elsewhere(
                cg::extract::EdgeKind          edge_kind,
                const cg::extract::CalleeMeta& meta,
                const std::vector<Entry>&      cands,
                const Entry&                   e) const -> bool
            {
                for (const Entry& o : cands)
                {
                    if (o.id == e.id || retired_.contains(o.id)
                        || o.file_id == e.file_id
                        || !kind_matches(edge_kind, o, meta))
                    {
                        continue;
                    }
                    if (o.parent == e.parent && o.ns == e.ns
                        && o.sig_hash == e.sig_hash
                        && o.const_method == e.const_method)
                    {
                        return true;
                    }
                }
                return false;
            }

            /**
             * @brief TU 域判定：域内候选恒可选；域外候选仅当无孪生（单一
             *        文件身份 = 外部链接或头文件共享行）时保留。
             *
             * @internal 外部函数的跨文件解析（TU A 调用 lib.cpp 的定义）
             *           不能被误伤。
             */
            [[nodiscard]]
            auto tu_scope_eligible(
                const std::unordered_set<cg::db::FileId>* tu_scope,
                cg::extract::EdgeKind                     edge_kind,
                const cg::extract::CalleeMeta&            meta,
                const std::vector<Entry>&                 cands,
                const Entry&                              e) const -> bool
            {
                return tu_scope == nullptr || tu_scope->contains(e.file_id)
                       || !twin_elsewhere(edge_kind, meta, cands, e);
            }
        };

        /**
         * @brief 符号与仲裁账目域：内存符号解析索引、未解析名观测与
         *        heal 清票受影响集。
         *
         * @internal 解析池侧的预载与复核查询、提交侧的 upsert 维护共享
         *           同一实例；heal 受影响集先读后删，与显式撤票同纪律。
         */
        struct SymLedger
        {
            SymLedger() = default;
            SymLedger(const SymLedger&) = delete;
            SymLedger& operator=(const SymLedger&) = delete;
            SymLedger(SymLedger&&) = delete;
            SymLedger& operator=(SymLedger&&) = delete;

            SymbolIndex                         sym_index_;
            std::map<std::string, std::int64_t> unresolved_names_;
            std::map<std::string, std::int64_t> unknown_names_;
            /** @brief heal 折叠删除 loser 文件时被 CASCADE 清票的符号集
             *         （归零仲裁候选的补集通道；先读后删，与显式撤票同纪
             *         律——删除交给 FK，受影响集交给记账块）。 */
            std::vector<cg::db::SymId> heal_vote_affected_;
        };
    } // namespace detail
} // namespace cg::graph
