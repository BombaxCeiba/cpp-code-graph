/**
 * @module cg.db.store.typehints
 *
 * @brief 图存储门面分层继承链的类型线索层 GraphStoreTypeHints：线索写入与各种读
 *        取投影、类型编号与类型集文本；线索读取共用的投影与解包辅助也在本单元。
 *
 * @internal
 * 图存储门面 cg.db.store 家族的单元。继承 cg.db.store.symbols。成员函数体与拆分
 * 前一字不改，只是类外定义的限定名从门面改成这一层。
 */
export module cg.db.store.typehints;

import std;
import sqlpp23.core;
import sqlpp23.sqlite3;
import cg.db.schema;
import cg.db.tables;
import cg.db.typeset;
export import cg.db.store.symbols;

namespace cg::db::store_detail
{
    /** @brief 变量名文本的连接表（线索表读取的投影与按文本排序共用同一
     *         别名）。 */
    export auto hint_var_text_table()
    {
        return tab::Str{}.as(tab::hint_str_var);
    }

    /**
     * @brief 线索表读取的统一投影：线索表的全部列，连接字符串表两次
     *        取出变量名文本与关联键文本。
     *
     * @internal 全部线索读取函数共用这一份投影，再各自加 where 与
     *           order_by。关联键编号为 0（没有关联键）时右表没有对应
     *           行、文本取空串，所以两个连接都是左连接。
     */
    export auto type_hint_select()
    {
        const tab::TypeHints th{};
        const auto           var_text = hint_var_text_table();
        const auto           rel_text = tab::Str{}.as(tab::hint_str_rel);
        return sqlpp::select(
                   th.hintId,
                   th.ownerId,
                   th.varId,
                   var_text.s.as(tab::hint_var_text),
                   th.fileId,
                   th.line,
                   th.col,
                   th.typeSet,
                   th.source,
                   th.confidence,
                   th.fallbackReason,
                   th.paramIndex,
                   th.relatedVar,
                   th.relatedKeyId,
                   rel_text.s.as(tab::hint_rel_text))
            .from(th.left_outer_join(var_text)
                      .on(th.varId == var_text.id)
                      .left_outer_join(rel_text)
                      .on(th.relatedKeyId == rel_text.id));
    }

    /**
     * @brief 线索读取语句的收尾：跑出来的每一行解包成 TypeHintRow。
     *
     * @internal 全部线索读取函数共用：语句各自拼 where 与 order_by，
     *           行集一律经这里解包。行集对象只能按非常量迭代，所以
     *           用转发引用接住语句刚跑出来的结果。
     */
    export template <typename Rows>
    auto to_hint_rows(Rows&& rows) -> std::vector<TypeHintRow>
    {
        std::vector<TypeHintRow> out;
        for (const auto& row : rows)
        {
            out.push_back(to_type_hint_row(row));
        }
        return out;
    }

    /**
     * @brief 图存储门面的类型线索层：线索写入与各种读取投影、类型编号与类型集文
     *        本。
     *
     * @internal
     * 分层继承链的一层：链头 GraphStoreBase 在 cg.db.store.base，门面
     * GraphStore 在 cg.db.store。本层继承 GraphStoreSymbols，只放成员函数，调用
     * 只能从上层到下层；函数体与拆分前一字不改，只是类外定义的限定名从门面改成
     * 这一层的类名。
     */
    export class GraphStoreTypeHints : public GraphStoreSymbols
    {
    public:
        using GraphStoreSymbols::GraphStoreSymbols;

        /**
         * @brief 写入一条类型线索（schema v10 派生数据；冲突静默去重）。
         *
         * @internal 变量名、关联键与每个类型键在这里驻留成字符串表编号，
         *           类型集编码成字节块；调用方只交文本。
         */
        void upsert_type_hint(const TypeHintWrite& w);
        /**
         * @brief 整表读取类型线索，确定性顺序（属主、变量名编号、文件、
         *        行、列、来源）。
         */
        [[nodiscard]]
        auto all_type_hints() -> std::vector<TypeHintRow>;
        /**
         * @brief 传播装载的全表读取。
         *
         * @internal 顺序是（属主、变量名文本、文件、行、列、来源）：变量名
         *           在库里是编号，语句连接字符串表取出文本再排。槽在内存
         *           里的先后由这个顺序决定，按文本排使它只由源码内容决定，
         *           不随变量名入库的先后漂移。
         */
        [[nodiscard]]
        auto load_type_hints_analysis() -> std::vector<TypeHintRow>;
        /**
         * @brief load_type_hints_analysis 的按文件投影（快照恢复的脏文件
         *        delta 专用）。
         *
         * @internal 只读 file_id 命中给定集合的行，排序与全表读一致（同一
         *           order_by），空集返回空——调用方据此走全量或纯快照路径。
         */
        [[nodiscard]]
        auto load_type_hints_analysis_files(const std::vector<FileId>& files)
            -> std::vector<TypeHintRow>;
        /**
         * @brief load_type_hints_analysis 的按来源投影（source == 给定值
         *        的全行集）。
         *
         * @internal 快照增量路径给保留槽回灌转型声称缓冲用：声称行只占
         *           hint 总量的极小子集（WHERE 走表扫但免整表物化），排序
         *           与全表读一致（同一 order_by）；文件级过滤（重读集排除）
         *           由调用方做——集是内存小集。
         */
        [[nodiscard]]
        auto load_type_hints_of_source(std::int64_t source)
            -> std::vector<TypeHintRow>;

        /**
         * @brief 单属主的类型线索读取（查询路径的属主点查）。
         *
         * @internal WHERE ownerId 走 type_hints_owner_var 复合索引前缀，
         *           排序是编号序。全表需求（分析装载、跨属主摘要）仍走
         *           all_type_hints 系。
         */
        [[nodiscard]]
        auto type_hints_of_owner(SymId owner) -> std::vector<TypeHintRow>;
        /**
         * @brief 指定来源+槽名的类型线索读取（WHERE 投影，全表读的过滤形）。
         *
         * @internal 供 dispatch 的 external_of 装载直取 R(I) 边界行：与
         *           all_type_hints 后内存过滤 source/var_name 的旧行集逐行
         *           相等（同列、同一 order_by，WHERE 只删行不改序不换列）。
         *           槽名先换成变量名编号，编号在字符串表里不存在就直接
         *           返回空。(source, varId) 无专用索引时引擎仍走表扫，但
         *           免整表物化与逐行反序列化。
         */
        [[nodiscard]]
        auto type_hints_of_source(
            std::int64_t     source,
            std::string_view var_name) -> std::vector<TypeHintRow>;
        /**
         * @brief 指定来源+关联键编号的类型线索读取（WHERE 投影）。
         *
         * @internal 取址证据行按"来源加被取址符号的唯一键编号"命中；排序
         *           与 all_type_hints 一致。
         */
        [[nodiscard]]
        auto type_hints_with_related(std::int64_t source, StrId related_key_id)
            -> std::vector<TypeHintRow>;

        /**
         * @brief 类型集的文本形态：给定类型编号数组，逐个反查字符串表，
         *        按文本字典序排好拼成 JSON 数组文本。
         *
         * @internal 输出层的反查口。库里与传播内存里都只有编号，要看文本
         *           的消费点（展示、测试断言）经这里取。
         */
        [[nodiscard]]
        auto type_set_text(std::span<const TypeId> ids) -> std::string;

        /**
         * @brief 类型键到类型编号的换算：取它在字符串表里的编号（第一次
         *        见到当场驻留）再收窄成 32 位。
         *
         * @internal 字符串表编号是 64 位，超出 32 位有符号范围时抛异常。
         *           全店只有这一处做收窄：线索写入与传播内存里的类型表
         *           都经这里拿编号。
         */
        [[nodiscard]]
        auto type_id_of(std::string_view type_key) -> TypeId;
    };

    void GraphStoreTypeHints::upsert_type_hint(const TypeHintWrite& w)
    {
        std::vector<TypeId> ids;
        ids.reserve(w.type_keys.size());
        for (const std::string& key : w.type_keys)
        {
            ids.push_back(type_id_of(key));
        }
        auto& ins = std::get<HINT_INSERT>(*impl_->st_);
        ins.parameters.ownerId = w.owner_id;
        ins.parameters.varId = intern(w.var_name);
        ins.parameters.fileId = w.file_id;
        ins.parameters.line = w.line;
        ins.parameters.col = w.col;
        set_blob_param(ins.parameters.typeSet, encode_type_set(ids));
        ins.parameters.source = w.source;
        ins.parameters.confidence = w.confidence;
        ins.parameters.fallbackReason = to_string_param(w.fallback_reason);
        ins.parameters.paramIndex = w.param_index;
        ins.parameters.relatedVar = to_string_param(w.related_var);
        ins.parameters.relatedKeyId =
            w.related_key.empty() ? 0 : intern(w.related_key);
        impl_->run(ins);
    }

    auto GraphStoreTypeHints::all_type_hints() -> std::vector<TypeHintRow>
    {
        const tab::TypeHints th{};
        return to_hint_rows(impl_->run(
            type_hint_select().order_by(
                th.ownerId.asc(),
                th.varId.asc(),
                th.fileId.asc(),
                th.line.asc(),
                th.col.asc(),
                th.source.asc())));
    }

    auto GraphStoreTypeHints::load_type_hints_analysis()
        -> std::vector<TypeHintRow>
    {
        const tab::TypeHints th{};
        const auto           var_text = hint_var_text_table();
        return to_hint_rows(impl_->run(
            type_hint_select().order_by(
                th.ownerId.asc(),
                var_text.s.asc(),
                th.fileId.asc(),
                th.line.asc(),
                th.col.asc(),
                th.source.asc())));
    }

    auto GraphStoreTypeHints::load_type_hints_analysis_files(
        const std::vector<FileId>& files) -> std::vector<TypeHintRow>
    {
        if (files.empty())
        {
            return {};
        }
        const std::vector<std::int64_t> id_list{files.begin(), files.end()};
        const tab::TypeHints            th{};
        const auto                      var_text = hint_var_text_table();
        return to_hint_rows(impl_->run(
            type_hint_select()
                .where(th.fileId.in(id_list))
                .order_by(
                    th.ownerId.asc(),
                    var_text.s.asc(),
                    th.fileId.asc(),
                    th.line.asc(),
                    th.col.asc(),
                    th.source.asc())));
    }

    auto GraphStoreTypeHints::load_type_hints_of_source(std::int64_t source)
        -> std::vector<TypeHintRow>
    {
        const tab::TypeHints th{};
        const auto           var_text = hint_var_text_table();
        return to_hint_rows(impl_->run(
            type_hint_select()
                .where(th.source == source)
                .order_by(
                    th.ownerId.asc(),
                    var_text.s.asc(),
                    th.fileId.asc(),
                    th.line.asc(),
                    th.col.asc(),
                    th.source.asc())));
    }

    auto GraphStoreTypeHints::type_hints_of_owner(SymId owner)
        -> std::vector<TypeHintRow>
    {
        const tab::TypeHints th{};
        return to_hint_rows(impl_->run(
            type_hint_select()
                .where(th.ownerId == owner)
                .order_by(
                    th.ownerId.asc(),
                    th.varId.asc(),
                    th.fileId.asc(),
                    th.line.asc(),
                    th.col.asc(),
                    th.source.asc())));
    }

    auto GraphStoreTypeHints::type_hints_of_source(
        std::int64_t     source,
        std::string_view var_name) -> std::vector<TypeHintRow>
    {
        const auto var_id = find_str(var_name);
        if (!var_id.has_value())
        {
            return {};
        }
        const tab::TypeHints th{};
        return to_hint_rows(impl_->run(
            type_hint_select()
                .where(th.source == source && th.varId == *var_id)
                .order_by(
                    th.ownerId.asc(),
                    th.varId.asc(),
                    th.fileId.asc(),
                    th.line.asc(),
                    th.col.asc(),
                    th.source.asc())));
    }

    auto GraphStoreTypeHints::type_hints_with_related(
        std::int64_t source,
        StrId        related_key_id) -> std::vector<TypeHintRow>
    {
        const tab::TypeHints th{};
        return to_hint_rows(impl_->run(
            type_hint_select()
                .where(th.source == source && th.relatedKeyId == related_key_id)
                .order_by(
                    th.ownerId.asc(),
                    th.varId.asc(),
                    th.fileId.asc(),
                    th.line.asc(),
                    th.col.asc(),
                    th.source.asc())));
    }

    auto GraphStoreTypeHints::type_id_of(std::string_view type_key) -> TypeId
    {
        const StrId id = intern(type_key);
        if (id > std::numeric_limits<TypeId>::max())
        {
            throw std::runtime_error(
                std::format(
                    "cg.db: type key id {} does not fit a 32-bit type id",
                    id));
        }
        return static_cast<TypeId>(id);
    }

    auto GraphStoreTypeHints::type_set_text(std::span<const TypeId> ids)
        -> std::string
    {
        std::vector<std::string> owned;
        owned.reserve(ids.size());
        for (const TypeId id : ids)
        {
            owned.push_back(str_of(static_cast<StrId>(id)));
        }
        const std::vector<std::string_view> keys{owned.begin(), owned.end()};
        return type_set_json(keys);
    }

} // namespace cg::db::store_detail
