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
import cg.util.cstd;
import cg.db;
import cg.extract;
import cg.analysis;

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
         * @internal 没有公开的插入接口，只能由 reconcile 产生。名字桶警报与
         *           删除名单只接受本类型，杜绝近似集合混入删除路径。
         */
        class CertainDeadSymbols
        {
        public:
            CertainDeadSymbols() = default;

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
            auto empty() const -> bool
            {
                return ids_.empty();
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
         * @brief 暂退集：本轮边解析前先从内存解析索引里跳过的符号集合，
         *        由确死集与重写集里的既有符号合并并向子成员级联得到。
         *
         * @internal 允许近似：重写集里实际存活的行会在阶段 A 重新写入时自动
         *           从 retired_ 复活；只有本轮确实不再写入的过期行继续跳过。
         *           与 CertainDeadSymbols 刻意分成两种类型，避免近似集合流向
         *           删除名单或名字桶警报。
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

            /**
             * @brief 把暂退集向子成员级联至不动点。
             *
             * @internal 增量驱动：首轮以当前集合起查，其后每轮只把上一轮新
             *           并入的子行交给 child_symbols，直到无新增。
             */
            void cascade_children(cg::db::GraphStore& store)
            {
                std::vector<cg::db::SymId> frontier(ids_.begin(), ids_.end());
                while (!frontier.empty())
                {
                    const std::vector<cg::db::SymId> kids =
                        cg::db::child_symbols(store, frontier);
                    frontier.clear();
                    for (const cg::db::SymId id : kids)
                    {
                        if (ids_.insert(id).second)
                        {
                            frontier.push_back(id);
                        }
                    }
                }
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
                std::uint32_t               flags = 0;
                cg::db::FileId              file_id =
                    0; // 定义所在文件（TU 域判据，见 resolve）
            };

            /** @brief resolve 的产物：符号 id 与获胜层级的置信度。 */
            struct ResolvedCallee
            {
                std::optional<cg::db::SymId> id;
                /** @brief 获胜层级（1.0 / 0.75 / 0.7 / 0.4）。 */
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
                    e.flags = row.flags;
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

            /**
             * @brief 清除提升的第 3 层歧义：本运行确死某符号后，其裸名从运行前
             *        的多候选变为恰剩一个（或多候选中剩唯一主模板——无签名
             *        依赖调用在第 3 层的落点）时为真。
             *
             * @internal
             * 参数类型限定为 CertainDeadSymbols，桶内被命中的每个成员都已经
             * 确证没有任何活着的投票者，不再需要事后终态复核回调。此类名字的
             * 调用点在多余候选存活期间被作为歧义丢弃，现在可能解析成功——且
             * 可能在语料任何位置，因为丢弃的站点不留任何存储行供悬垂边波跟踪。
             * 按类别细分计数（函数形候选供 calls/overrides 的第 3 层类别过滤；
             * 全类别计数覆盖 type_alias 过滤的超集，过近似安全），使清除后名字
             * 仍歧义（无解析变化）或清空（无物可解析）的情形不升级。
             */
            [[nodiscard]]
            auto purge_lifts_name_ambiguity(
                const CertainDeadSymbols& dead) const -> bool
            {
                if (dead.empty())
                {
                    return false;
                }
                // CCG_DEBUG_PURGE=1：升级判定观测（爆发归因与头级缓存启用判定共
                // 用）。命中桶逐个点名（触发名字与清除前后的候选计数），
                // 触碰桶与清除符号数汇总——无论命中与否都打，便于把
                // 「不升级的爆发」与「升级」区分开。
                const bool trace_purge =
                    cg::util::cstd::get_env("CCG_DEBUG_PURGE").has_value();
                std::size_t touched_buckets = 0;
                for (const auto& [name, bucket] : by_name_)
                {
                    std::size_t  pre_fn = 0;
                    std::size_t  post_fn = 0;
                    std::size_t  pre_fn_tpl = 0;
                    std::size_t  post_fn_tpl = 0;
                    std::size_t  pre_any = 0;
                    std::size_t  post_any = 0;
                    bool         touches = false;
                    const Entry* survivor = nullptr;
                    for (const Entry& e : bucket)
                    {
                        const bool is_dead = dead.contains(e.id);
                        touches = touches || is_dead;
                        ++pre_any;
                        if (!is_dead)
                        {
                            ++post_any;
                            survivor = &e;
                        }
                        if (!cg::db::is_callable(e.kind))
                        {
                            continue;
                        }
                        ++pre_fn;
                        if (!is_dead)
                        {
                            ++post_fn;
                        }
                        if ((e.flags & cg::db::sym_flags::is_template) != 0)
                        {
                            ++pre_fn_tpl;
                            if (!is_dead)
                            {
                                ++post_fn_tpl;
                            }
                        }
                    }
                    if (!touches || post_any == 0)
                    {
                        continue;
                    }
                    ++touched_buckets;
                    if (pre_fn >= 2
                        && (post_fn == 1
                            || (post_fn >= 2 && pre_fn_tpl >= 2
                                && post_fn_tpl == 1)))
                    {
                        trace_purge_bucket(
                            trace_purge,
                            "HIT-fn",
                            name,
                            pre_fn,
                            post_fn,
                            pre_fn_tpl,
                            post_fn_tpl,
                            pre_any,
                            post_any,
                            survivor != nullptr ? *survivor : Entry{});
                        return true;
                    }
                    if (pre_any >= 2 && post_any == 1)
                    {
                        trace_purge_bucket(
                            trace_purge,
                            "HIT-any",
                            name,
                            pre_fn,
                            post_fn,
                            pre_fn_tpl,
                            post_fn_tpl,
                            pre_any,
                            post_any,
                            survivor != nullptr ? *survivor : Entry{});
                        return true;
                    }
                }
                if (trace_purge)
                {
                    try
                    {
                        std::println(
                            std::cerr,
                            "PURGE LIFT miss touched_buckets={} "
                            "purged={}",
                            touched_buckets,
                            dead.size());
                    }
                    catch (...)
                    {
                    }
                }
                return false;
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
             *        无唯一匹配"（诚实歧义）。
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
             * @brief 三层级联解析一个被调用者元数据到符号 id。
             *
             * 返回值携带获胜层级的置信度（1.0 / 0.75 / 0.7 / 0.4）。
             *
             * @internal
             * 类别过滤：calls/overrides 仅函数形候选；type_alias 取记录与类型
             * 别名；uses 恒为记录——延迟 USES 目标（项目前置声明）的规范化
             * 遍历已剥掉 typedef，终点必是记录。
             * 层级：第 1 层名字 + 父类 + 命名空间 + 签名全精确（重载正确、
             * const 方法感知）；第 2 层名字 + 父类、命名空间尾精确；第 3 层
             * 项目内裸名唯一（歧义 = 不解析，计数超 8 即足证歧义而提前截断）。
             * 无签名的依赖调用（模板体、未实例化）在同名候选中取唯一主模板
             * 作既定落点（"调用落在模板的符号上"）。
             *
             * TU 域（internal-linkage 串线修复，早期反馈）：
             * - 定义：身份 = (父类, 命名空间, 签名, const)（第 1 层等价类）。
             *   同一身份在 ≥2 个文件各有定义行 = "跨 TU 孪生"。symbols 表只存
             *   定义（visitor 以 is_definition 门控），而 ODR 禁止外部链接实体
             *   多处定义，因此孪生必是 static/匿名命名空间函数（或记录）的
             *   逐 TU 拷贝——FooBiz 在 SampleStore.cpp 与
             *   SampleScheduler.cpp 各一份的形状。孪生候选仅在定义文件属于
             *   发射这条边的 TU（tu_scope，本 TU 符号定义文件的全集，含头）
             *   时可选；三层全部沿用同一判定，域内无候选则按序降级直至
             *   不解析。
             * - soundness 边界：ODR 违例的双外部定义会被同判为孪生——选本
             *   TU 的那份不劣于原先的桶序首个；单一文件内的 static 与匿名
             *   ns 同名同签名共存时二者皆在域内，桶序判定（同为合法目标）。
             *   单文件 internal-linkage 符号（项目里唯一同名定义）无孪生可
             *   侦测，仍按全局解析——提取侧无链接性旗标，图合并侧不可分；
             *   完整修复需 visitor 记 clang_getCursorLinkage，超出本簇文件
             *   边界。
             * - fallback 清单：域内无孪生候选 → 维持不解析（计入
             *   unresolved/ambiguous，knows_name 区分口径不变）；tu_scope 为
             *   nullptr（裸名无跨文件定义）→ 行为与旧版逐字节一致；同文件
             *   内的调用照常解析（站点文件天然在域内）。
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
                    if (retired_.contains(e.id) || !kind_matches(edge_kind, e)
                        || !tu_scope_eligible(tu_scope, cands, e))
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
                // 重载归属判定（名字段之前的窄闸）：同名候选里"非模板+
                // 模板"并存、调用点实参是依赖类型（模板上下文——clang 已把
                // 调用解析到模板版但隐式实例符号不入库）时，选唯一模板版。
                // 判不动（多模板/无模板/无依赖标志）走原名字段——宁缺原序
                // 不硬改（防先入库非模板版吃掉全部调用归属的实测形态）。
                if (meta.arg_dep)
                {
                    std::optional<cg::db::SymId> sole_tmpl;
                    int                          tmpl_count = 0;
                    for (const Entry& e : cands)
                    {
                        if (retired_.contains(e.id)
                            || !kind_matches(edge_kind, e)
                            || !tu_scope_eligible(tu_scope, cands, e)
                            || e.parent != meta.parent
                            || !cg::analysis::ns_tail_match(e.ns, meta.ns))
                        {
                            continue;
                        }
                        if ((e.flags & cg::db::sym_flags::is_template) != 0)
                        {
                            ++tmpl_count;
                            if (tmpl_count == 1)
                            {
                                sole_tmpl = e.id;
                            }
                        }
                    }
                    if (tmpl_count == 1)
                    {
                        return ResolvedCallee{
                            .id = sole_tmpl,
                            .confidence = 0.75};
                    }
                }
                for (const Entry& e : cands)
                {
                    if (retired_.contains(e.id) || !kind_matches(edge_kind, e)
                        || !tu_scope_eligible(tu_scope, cands, e))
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
                std::optional<cg::db::SymId> only;
                std::size_t                  hits = 0;
                std::size_t                  template_hits = 0;
                std::optional<cg::db::SymId> sole_template;
                for (const Entry& e : cands)
                {
                    if (retired_.contains(e.id) || !kind_matches(edge_kind, e)
                        || !tu_scope_eligible(tu_scope, cands, e))
                    {
                        continue;
                    }
                    ++hits;
                    if (hits == 1)
                    {
                        only = e.id;
                    }
                    if ((e.flags & cg::db::sym_flags::is_template) != 0)
                    {
                        ++template_hits;
                        if (template_hits == 1)
                        {
                            sole_template = e.id;
                        }
                    }
                    if (hits > 8)
                    {
                        break;
                    }
                }
                if (hits == 1)
                {
                    return ResolvedCallee{.id = only, .confidence = 0.4};
                }
                if (hits > 1 && sole_template.has_value()
                    && !meta.sig_hash.has_value())
                {
                    return ResolvedCallee{
                        .id = sole_template,
                        .confidence = 0.4};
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
             * @internal calls/overrides 仅函数形候选；type_alias 取记录与
             *           类型别名；uses 恒为记录——延迟 USES 目标（项目前
             *           置声明）的规范化遍历已剥掉 typedef，终点必是记录。
             */
            [[nodiscard]]
            static auto kind_matches(
                cg::extract::EdgeKind edge_kind,
                const Entry&          e) -> bool
            {
                switch (edge_kind)
                {
                case cg::extract::EdgeKind::Calls:
                case cg::extract::EdgeKind::Overrides:
                    return cg::db::is_callable(e.kind);
                case cg::extract::EdgeKind::TypeAlias:
                    return e.kind == cg::db::SymbolKind::Record
                           || e.kind == cg::db::SymbolKind::TypeAlias;
                case cg::extract::EdgeKind::Uses:
                    return e.kind == cg::db::SymbolKind::Record;
                default:
                    return true;
                }
            }

            /**
             * @brief 孪生判据：同身份（父类/命名空间/签名/const/函数形
             *        类别）在别的文件另有一份定义。
             *
             * @internal 只看未 retire 的候选。仅对域外候选求值（域内恒
             *           可选、tu_scope 为空时短路），最坏 O(bucket)，与
             *           各层主扫同阶。
             */
            [[nodiscard]]
            auto twin_elsewhere(const std::vector<Entry>& cands, const Entry& e)
                const -> bool
            {
                for (const Entry& o : cands)
                {
                    if (o.id == e.id || retired_.contains(o.id)
                        || o.file_id == e.file_id)
                    {
                        continue;
                    }
                    if (o.parent == e.parent && o.ns == e.ns
                        && o.sig_hash == e.sig_hash
                        && o.const_method == e.const_method
                        && cg::db::is_callable(o.kind)
                               == cg::db::is_callable(e.kind))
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
                const std::vector<Entry>&                 cands,
                const Entry&                              e) const -> bool
            {
                return tu_scope == nullptr || tu_scope->contains(e.file_id)
                       || !twin_elsewhere(cands, e);
            }

            /**
             * @brief 清除升级判定的逐桶观测行。
             *
             * @internal 命中桶逐个点名（触发名字与清除前后的候选计数），
             *           CCG_DEBUG_PURGE=1 时才打印（爆发归因与头级缓存
             *           启用判定共用的观测面）。
             */
            static void trace_purge_bucket(
                bool               trace,
                std::string_view   verdict,
                const std::string& bucket_name,
                std::size_t        pre_fn_n,
                std::size_t        post_fn_n,
                std::size_t        pre_fn_tpl_n,
                std::size_t        post_fn_tpl_n,
                std::size_t        pre_any_n,
                std::size_t        post_any_n,
                const Entry&       survivor)
            {
                if (!trace)
                {
                    return;
                }
                try
                {
                    std::println(
                        std::cerr,
                        "PURGE LIFT {} name='{}' pre_fn={} post_fn={} "
                        "pre_tpl={} post_tpl={} pre_any={} post_any={} "
                        "survivor_id={} survivor_file={} survivor_sig={}",
                        verdict,
                        bucket_name,
                        pre_fn_n,
                        post_fn_n,
                        pre_fn_tpl_n,
                        post_fn_tpl_n,
                        pre_any_n,
                        post_any_n,
                        survivor.id,
                        survivor.file_id,
                        survivor.sig_hash.has_value()
                            ? std::format("{}", *survivor.sig_hash)
                            : std::string{"-"});
                }
                catch (...)
                {
                }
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
