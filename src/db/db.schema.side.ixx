/**
 * @module cg.db.schema.side
 *
 * @brief 模板实例证据、见到实例、实例使用点、未解析调用与回调交付事实五张旁路表
 *        的写入载荷与查询行类型，以及模板依赖调用站点的身份键。
 *
 * @internal cg.db.schema 的旁路表部分：经 cg.db.store.unresolved 再导出给提交段
 *           与查询面；编号类型沿用 cg.db.schema 的定义。
 */
export module cg.db.schema.side;

import std;
import cg.util;
import cg.db.schema;

export namespace cg::db
{
    /** @brief 模板依赖调用的一个站点身份（用于证据表查询与增量定点同步）。 */
    struct TemplateCallSite
    {
        SymId  src_id = 0;
        FileId site_file_id = 0;
        int    site_line = 0;
        int    site_col = 0;
        bool   operator==(const TemplateCallSite&) const = default;
        auto   operator<=>(const TemplateCallSite&) const = default;
    };

    /**
     * @brief TemplateCallSite 的哈希函数对象。
     *
     * 调用运算符在 GCC 编译器下不承诺不抛出，原因见 cg::util::is_gcc。
     */
    struct TemplateCallSiteHash
    {
        [[nodiscard]]
        auto operator()(const TemplateCallSite& s) const
            noexcept(!cg::util::is_gcc) -> std::size_t
        {
            std::size_t h = cg::util::mix_hash(
                static_cast<std::size_t>(s.src_id),
                static_cast<std::size_t>(s.site_file_id));
            h = cg::util::mix_hash(h, static_cast<std::size_t>(s.site_line));
            return cg::util::mix_hash(h, static_cast<std::size_t>(s.site_col));
        }
    };

    /** @brief template_call_evidence 写载荷。 */
    struct TemplateCallEvidenceWrite
    {
        SymId            src_id = 0;
        FileId           site_file_id = 0;
        int              site_line = 0;
        int              site_col = 0;
        SymId            dst_id = 0;
        std::string_view inst_display;
        std::string_view inst_usr;
        std::string_view callee_text;
        std::string_view unresolved_reason;
        bool             is_virtual = false;
        std::string_view static_receiver_key;
    };

    /**
     * @brief 单个模板依赖虚调用站点按目标虚方法聚合的静态接收者类型表：
     *        键为目标虚方法 unique_key，值为排序去重后的真实静态接收者记录键。
     */
    using VirtualTargetReceivers =
        std::map<std::string, std::vector<std::string>>;

    /**
     * @brief 将一份按目标虚方法聚合的静态接收者表并入目标映射（同目标虚方法
     *        的接收者键合并后升序去重）。
     */
    inline void merge_virtual_target_receivers(
        VirtualTargetReceivers&       dst,
        const VirtualTargetReceivers& src)
    {
        for (const auto& [callee_key, recv_keys] : src)
        {
            std::vector<std::string>& merged = dst[callee_key];
            merged.insert(merged.end(), recv_keys.begin(), recv_keys.end());
            std::ranges::sort(merged);
            merged.erase(
                std::unique(merged.begin(), merged.end()),
                merged.end());
        }
    }

    /**
     * @brief 从以 TemplateCallSite 为键的映射中提取升序排列的站点键列表。
     */
    template <typename SiteMap>
    [[nodiscard]]
    inline auto sorted_template_sites_of(const SiteMap& site_map)
        -> std::vector<TemplateCallSite>
    {
        std::vector<TemplateCallSite> sites;
        sites.reserve(site_map.size());
        for (const auto& [site, _] : site_map)
        {
            sites.push_back(site);
        }
        std::ranges::sort(sites);
        return sites;
    }

    /** @brief 模板依赖调用站点的源码原文与原因（增量证据归零时补回用）。 */
    struct TemplateSiteFallback
    {
        std::string callee_text;
        std::string reason;
    };

    /** @brief unresolved_calls 写载荷。 */
    struct UnresolvedCallWrite
    {
        SymId            src_id = 0;
        FileId           site_file_id = 0;
        int              site_line = 0;
        int              site_col = 0;
        std::string_view callee_text;
        std::string_view reason;
        bool             is_dependent = false;
    };

    /** @brief unresolved_calls 查询行。 */
    struct UnresolvedCallRow
    {
        SymId       src_id = 0;
        FileId      site_file_id = 0;
        int         site_line = 0;
        int         site_col = 0;
        std::string callee_text;
        std::string reason;
        bool        is_dependent = false;
    };

    /** @brief template_seen_instances 写载荷。 */
    struct TemplateSeenInstWrite
    {
        SymId            src_id = 0;
        std::string_view inst_display;
        std::string_view inst_usr;
        bool             truncated = false;
    };

    /** @brief template_seen_instances 查询行。 */
    struct TemplateSeenInstRow
    {
        SymId       src_id = 0;
        std::string inst_display;
        std::string inst_usr;
        bool        truncated = false;
    };

    /**
     * @brief 模板实例三张旁路表的整表读取行（符号编号与文件编号原样，供增量
     *        等价验证逐行比对）。
     */
    struct TemplateSideRow
    {
        FileId      entry_file_id = 0; ///< 贡献条目的主文件
        std::string entry_digest;      ///< 贡献条目的命令摘要
        std::string table;             ///< 表名：evidence、seen 或 inst_call
        SymId       src_id = 0;        ///< 主模板符号（实例使用点表里是调用者）
        FileId      site_file_id = 0;
        int         site_line = 0;
        int         site_col = 0;
        SymId       dst_id = 0; ///< 被调目标或被调主模板
        std::string inst_display;
        std::string inst_usr;
        std::string callee_text;
        std::string unresolved_reason;
        bool        is_virtual = false;
        bool        truncated = false;
        std::string static_receiver_key;
    };

    /** @brief template_call_evidence 查询行（供按实例过滤 callees 使用）。 */
    struct TemplateCallEvidenceRow
    {
        FileId      site_file_id = 0;
        int         site_line = 0;
        SymId       dst_id = 0;
        std::string inst_usr;
        bool        is_virtual = false;
        std::string static_receiver_key;
    };

    /** @brief template_inst_calls 写载荷。 */
    struct TemplateInstCallWrite
    {
        SymId            caller_id = 0;
        SymId            callee_id = 0;
        FileId           site_file_id = 0;
        int              site_line = 0;
        int              site_col = 0;
        std::string_view inst_display;
        std::string_view inst_usr;
    };

    /** @brief template_inst_calls 查询行（供 callers 标注与按实例过滤使用）。
     */
    struct TemplateInstCallRow
    {
        SymId       caller_id = 0;
        FileId      site_file_id = 0;
        int         site_line = 0;
        std::string inst_display;
        std::string inst_usr;
    };

    /**
     * @brief callback_handoff_sites 写载荷：调用者在某调用点把目标交给接收方
     *        函数的第 param_index 个形参，依据是事实主体 inst_usr 的来源位。
     *
     * @internal 事实主体与 callback_param_evidence 同一模型：空串是接收方函数的
     *           通用主体（非模板函数或模板模式体），非空是某个实例；
     *           source_bits 是该主体在该调用点实际生效的来源位（edge_attrs 的
     *           callback_source_called、callback_source_stored、
     *           callback_source_forwarded 的并集）。主键前四列（起点、目标、
     *           站点文件、站点行）就是 callback_reg 边的自然键。
     */
    struct CallbackHandoffWrite
    {
        SymId            src_id = 0;
        SymId            dst_id = 0;
        FileId           site_file_id = 0;
        int              site_line = 0;
        int              site_col = 0;
        SymId            callee_id = 0;
        int              param_index = 0;
        std::string_view inst_usr;
        std::uint32_t    source_bits = 0;
    };

    /** @brief callback_handoff_sites 查询行（字段与写载荷一一对应，实例编号
     *        持有文本）。
     */
    struct CallbackHandoffRow
    {
        SymId         src_id = 0;
        SymId         dst_id = 0;
        FileId        site_file_id = 0;
        int           site_line = 0;
        int           site_col = 0;
        SymId         callee_id = 0;
        int           param_index = 0;
        std::string   inst_usr;
        std::uint32_t source_bits = 0;
    };

} // namespace cg::db
