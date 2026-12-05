/**
 * @module cg.db.store.contrib
 *
 * @brief 图存储门面分层继承链的贡献登记层 GraphStoreContrib：条目映射与投票、撤
 *        票、归零仲裁。
 *
 * @internal
 * 图存储门面 cg.db.store 家族的单元。继承 cg.db.store.payload。成员函数体与拆分
 * 前一字不改，只是类外定义的限定名从门面改成这一层。
 */
export module cg.db.store.contrib;

import std;
import cg.db.schema;
export import cg.db.store.payload;

namespace cg::db::store_detail
{
    /**
     * @brief 图存储门面的贡献登记层：条目映射与投票、撤票、归零仲裁。
     *
     * @internal
     * 分层继承链的一层：链头 GraphStoreBase 在 cg.db.store.base，门面
     * GraphStore 在 cg.db.store。本层继承 GraphStorePayload，只放成员函数，调用
     * 只能从上层到下层；函数体与拆分前一字不改，只是类外定义的限定名从门面改成
     * 这一层的类名。
     */
    export class GraphStoreContrib : public GraphStorePayload
    {
    public:
        using GraphStorePayload::GraphStorePayload;

        /**
         * @name 贡献登记（schema v18，行生老病死记账制）。
         *
         * @internal 对外仍按（文件，命令摘要）称呼条目，条目身份与
         *           fingerprints/failures 同款；库里一票 = (sym_id,
         *           entry_id) 一行，entry_id 指向条目映射表
         *           contrib_entries（摘要文本只在那张表存一份，同一对再
         *           出现复用原有的行）。调用时序纪律：全部投票与撤票都
         *           发生在提交段同一事务内（映射行与票同事务写入，崩溃
         *           一致性由事务回滚保证）；归零仲裁
         *           （zero_contribution_symbols）必须最后跑，其结果在
         *           dispatch 装载前经 erase_symbols 删除。
         */
        ///@{
        /**
         * @brief 投票（幂等）：本条目对 `ids` 里每个符号各投一票。
         *
         * @param digest 条目命令摘要（调用方持有 freshness 扫描算得的那
         *               份，与 fingerprints/failures 的键逐字节一致）。
         *
         * @internal `ids` 顺序任意：这里先排成符号编号升序、去重再逐行
         *           插入，两棵树按序填充。
         */
        void contribute_symbols(
            FileId                 file,
            std::string_view       digest,
            std::span<const SymId> ids);

        /**
         * @brief 条目旧票读取（差集撤票的输入）：该 (file, digest) 当前
         *        投过票的全部符号，sym_id 升序。
         */
        [[nodiscard]]
        auto contributions_of_entry(FileId file, std::string_view digest)
            -> std::vector<SymId>;

        /** @brief 撤一票（全键；行不存在时是幂等空操作）。 */
        void retract_contribution(
            SymId            sym,
            FileId           file,
            std::string_view digest);

        /**
         * @brief 整条目撤票（条目退役），返回受影响的符号集（归零仲裁
         *        候选）。
         */
        auto retract_entry_contributions(FileId file, std::string_view digest)
            -> std::vector<SymId>;

        /**
         * @brief 整文件撤票（全败清除/盘缺/抹除），返回受影响的符号集。
         */
        auto retract_file_contributions(FileId file) -> std::vector<SymId>;

        /**
         * @brief 条目旧票读取的整文件形态（只读不删；heal 折叠等"删除
         *        交给外键、受影响集交给调用方"的场景）。
         */
        [[nodiscard]]
        auto contributions_of_file(FileId file) -> std::vector<SymId>;

        /**
         * @brief 归零仲裁：candidates 里已无任何剩余票的符号（PK 前缀
         *        EXISTS 探测），保持输入序。
         *
         * @internal 调用方保证 candidates 恰是本批全部撤票动作触及的
         *           符号——行从创建起至少有一票（发射即投票），“从有票
         *           变零票”必经一次撤票，因此归零集是撤票集的子集。
         */
        [[nodiscard]]
        auto zero_contribution_symbols(std::span<const SymId> candidates)
            -> std::vector<SymId>;

        /**
         * @brief 按符号反查投票条目：给该符号投过票的全部条目身份（主
         *        文件编号，命令摘要），主文件编号升序。
         *
         * @internal 覆盖末日对账的判死依据：缺席键只有给它投票的条目全
         *           是本批成功条目时才是死亡证据——批外条目没有重新提
         *           取，仍可能发射它。
         */
        [[nodiscard]]
        auto voters_of_symbol(SymId sym)
            -> std::vector<std::pair<FileId, std::string>>;
        ///@}

    private:
        /**
         * @internal 条目映射表里（文件，命令摘要）对应的条目编号；这个
         *           条目还没有映射行时无值。条目编号不做内存缓存：文件行
         *           被删时映射行随外键级联消失，编号可能被新条目复用，
         *           每次都问库。
         */
        [[nodiscard]]
        auto contrib_entry_of_(FileId file, std::string_view digest)
            -> std::optional<std::int64_t>;

        /** @internal 同上，但这个条目第一次插票时建映射行。 */
        auto intern_contrib_entry_(FileId file, std::string_view digest)
            -> std::int64_t;

        /** @internal 某个条目当前投过票的全部符号，sym_id 升序。 */
        [[nodiscard]]
        auto votes_of_entry_(std::int64_t entry) -> std::vector<SymId>;
    };

    auto GraphStoreContrib::contrib_entry_of_(
        FileId           file,
        std::string_view digest) -> std::optional<std::int64_t>
    {
        auto& sel = std::get<CONTRIB_ENTRY_OF_KEY>(*impl_->st_);
        sel.parameters.fileId = file;
        sel.parameters.cmdDigest = to_string_param(digest);
        auto                        rows = impl_->run(sel);
        std::optional<std::int64_t> found;
        for (const auto& row : rows)
        {
            found = row.entryId;
        }
        return found;
    }

    auto GraphStoreContrib::intern_contrib_entry_(
        FileId           file,
        std::string_view digest) -> std::int64_t
    {
        auto& ins = std::get<CONTRIB_ENTRY_INSERT>(*impl_->st_);
        ins.parameters.fileId = file;
        ins.parameters.cmdDigest = to_string_param(digest);
        const auto result = impl_->run(ins);
        if (result.affected_rows != 0)
        {
            return result.last_insert_id; // 新 rowid 就是条目编号
        }
        // 冲突（这一对已经有映射行）：落到按键 select。
        const auto found = contrib_entry_of_(file, digest);
        if (!found.has_value())
        {
            throw std::runtime_error(
                "cg.db: contrib entry row disappeared between upsert and "
                "select");
        }
        return *found;
    }

    auto GraphStoreContrib::votes_of_entry_(std::int64_t entry)
        -> std::vector<SymId>
    {
        std::vector<SymId> out;
        auto&              sel = std::get<CONTRIB_OF_ENTRY>(*impl_->st_);
        sel.parameters.entryId = entry;
        auto rows = impl_->run(sel);
        for (const auto& row : rows)
        {
            out.push_back(static_cast<SymId>(row.symId));
        }
        return out;
    }

    void GraphStoreContrib::contribute_symbols(
        FileId                 file,
        std::string_view       digest,
        std::span<const SymId> ids)
    {
        if (ids.empty())
        {
            return;
        }
        const std::int64_t entry = intern_contrib_entry_(file, digest);
        // 符号编号排成升序、去重再插：票表的两棵树按序填充，页内不留
        // 乱序插入劈出来的洞；重复的编号本来就只会留下第一行。
        std::vector<SymId> sorted(ids.begin(), ids.end());
        std::ranges::sort(sorted);
        sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
        auto& ins = std::get<CONTRIB_INSERT>(*impl_->st_);
        ins.parameters.entryId = entry;
        for (const SymId id : sorted)
        {
            ins.parameters.symId = id;
            impl_->run(ins);
        }
    }

    auto GraphStoreContrib::contributions_of_entry(
        FileId           file,
        std::string_view digest) -> std::vector<SymId>
    {
        const auto entry = contrib_entry_of_(file, digest);
        if (!entry.has_value())
        {
            return {}; // 这个条目从来没有投过票
        }
        return votes_of_entry_(*entry);
    }

    void GraphStoreContrib::retract_contribution(
        SymId            sym,
        FileId           file,
        std::string_view digest)
    {
        const auto entry = contrib_entry_of_(file, digest);
        if (!entry.has_value())
        {
            return; // 这个条目从来没有投过票：幂等空操作
        }
        auto& del = std::get<CONTRIB_DEL_ONE>(*impl_->st_);
        del.parameters.symId = sym;
        del.parameters.entryId = *entry;
        impl_->run(del);
    }

    auto GraphStoreContrib::retract_entry_contributions(
        FileId           file,
        std::string_view digest) -> std::vector<SymId>
    {
        const auto entry = contrib_entry_of_(file, digest);
        if (!entry.has_value())
        {
            return {}; // 这个条目从来没有投过票
        }
        // 先读后删：受影响符号集是归零仲裁的输入，必须在删除前物化。
        std::vector<SymId> affected = votes_of_entry_(*entry);
        auto&              del = std::get<CONTRIB_DEL_ENTRY>(*impl_->st_);
        del.parameters.entryId = *entry;
        impl_->run(del);
        return affected;
    }

    auto GraphStoreContrib::contributions_of_file(FileId file)
        -> std::vector<SymId>
    {
        std::vector<SymId> out;
        auto&              sel = std::get<CONTRIB_OF_FILE>(*impl_->st_);
        sel.parameters.fileId = file;
        auto rows = impl_->run(sel);
        for (const auto& row : rows)
        {
            out.push_back(static_cast<SymId>(row.symId));
        }
        return out;
    }

    auto GraphStoreContrib::retract_file_contributions(FileId file)
        -> std::vector<SymId>
    {
        // 先读后删（条目整撤同款纪律）：受影响符号集是归零仲裁的输入。
        std::vector<SymId> affected = contributions_of_file(file);
        auto&              del = std::get<CONTRIB_DEL_FILE>(*impl_->st_);
        del.parameters.fileId = file;
        impl_->run(del);
        return affected;
    }

    auto GraphStoreContrib::zero_contribution_symbols(
        std::span<const SymId> candidates) -> std::vector<SymId>
    {
        std::vector<SymId> out;
        auto&              sel = std::get<CONTRIB_EXISTS>(*impl_->st_);
        for (const SymId id : candidates)
        {
            sel.parameters.symId = id;
            auto rows = impl_->run(sel);
            bool has_vote = false;
            // 循环跑到 DONE（LIMIT 1 最多一行；本店游标纪律）。
            for (const auto& row : rows)
            {
                static_cast<void>(row);
                has_vote = true;
            }
            if (!has_vote)
            {
                out.push_back(id);
            }
        }
        return out;
    }

    auto GraphStoreContrib::voters_of_symbol(SymId sym)
        -> std::vector<std::pair<FileId, std::string>>
    {
        std::vector<std::pair<FileId, std::string>> out;
        auto& sel = std::get<CONTRIB_VOTERS_OF_SYM>(*impl_->st_);
        sel.parameters.symId = sym;
        auto rows = impl_->run(sel);
        for (const auto& row : rows)
        {
            out.emplace_back(
                static_cast<FileId>(row.fileId),
                std::string{row.cmdDigest});
        }
        return out;
    }

} // namespace cg::db::store_detail
