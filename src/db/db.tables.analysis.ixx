module;
#include <sqlpp23/core/name/create_name_tag.h>

/**
 * @module cg.db.tables.analysis
 *
 * @brief 图数据库表模型四组当中的分析产物组（命名空间 cg::db::tab），经入口模块
 *        cg.db.tables 再导出：传播槽终态（AnalysisSlots）、透传包装
 *        （PassthroughWrappers）、实例桥传入侧（ExternalParamArgs）、实例桥体内
 *        调用侧（ExternalInvokes）、回调形参证据（CallbackParamEvidence）、回调
 *        交付事实（CallbackHandoffSites）、编译条目映射（ContribEntries）
 *        与符号贡献登记（SymbolContributions）八张表。
 *
 * 表模型的写法、名字标签为什么上提、全局模块片段为什么只有名字标签宏头，见入口
 * 模块 cg.db.tables 的说明。
 */
export module cg.db.tables.analysis;

import std;
import sqlpp23.core;

/**
 * @brief 本文件的 sqlpp23 表模型。
 *
 * @internal
 * 手写 sqlpp23 模式（正常应由 sqlpp23-ddl2cpp 生成），形状遵循 sqlpp23 自家生成
 * 头的形态。标识符刻意镜像生成头形状：尾下划线表结构体、camelCase 的 cpp 访问
 * 器；SQL 列名/表名取宏的第一个实参保持不变——改成项目 snake_case 风格会偏离这里
 * 手工镜像的生成形态。
 */
// NOLINTBEGIN(readability-identifier-naming)
namespace cg::db::tab
{

    export struct AnalysisSlots_OwnerKeyId_tag
    {
        SQLPP_NAME_TAG_GUTS(owner_key_id, ownerKeyId);
    };
    export struct AnalysisSlots_VarId_tag
    {
        SQLPP_NAME_TAG_GUTS(var_id, varId);
    };
    export struct AnalysisSlots_TypeSet_tag
    {
        SQLPP_NAME_TAG_GUTS(type_set, typeSet);
    };
    export struct AnalysisSlots_Confidence_tag
    {
        SQLPP_NAME_TAG_GUTS(confidence, confidence);
    };
    export struct AnalysisSlots_Source_tag
    {
        SQLPP_NAME_TAG_GUTS(source, source);
    };
    export struct AnalysisSlots_Reason_tag
    {
        SQLPP_NAME_TAG_GUTS(reason, reason);
    };
    export struct AnalysisSlots_Truncated_tag
    {
        SQLPP_NAME_TAG_GUTS(truncated, truncated);
    };
    export struct AnalysisSlots_Ver_tag
    {
        SQLPP_NAME_TAG_GUTS(ver, ver);
    };
    export struct AnalysisSlots_AliasOwnerId_tag
    {
        SQLPP_NAME_TAG_GUTS(alias_owner_id, aliasOwnerId);
    };
    export struct AnalysisSlots_AliasVarId_tag
    {
        SQLPP_NAME_TAG_GUTS(alias_var_id, aliasVarId);
    };
    export struct AnalysisSlots_RetOwnerId_tag
    {
        SQLPP_NAME_TAG_GUTS(ret_owner_id, retOwnerId);
    };
    export struct AnalysisSlots_RetVarId_tag
    {
        SQLPP_NAME_TAG_GUTS(ret_var_id, retVarId);
    };

    /**
     * @brief 传播槽终态持久化（schema v12）：每个 (owner_key_id,
     * var_id) 传播槽一行，记录最近一次提交段的固定点输出。增量批装载它做
     *        warm start，非脏闭包槽直接沿用、闭包槽从初始值重算。
     *
     * @internal 除 type_set/truncated/ver 外，还持久化
     * confidence/source/reason（写回列的 byte 级等价需要槽级终态置信度，
     * 它们无法从 type_set 复原）与四个源槽编号列（上次运行解析出的函数内
     * 别名/返回值传播源槽——删除/漂移检测的旧边见证）。属主存符号唯一键
     * 在字符串表里的编号：符号行被 purge 重建后行号漂移，唯一键编号才是
     * 稳定身份；变量名与两个源槽的变量名同样存字符串表编号，源槽的属主
     * 存唯一键编号，四个源槽编号列全是 0 表示没有。type_set 是类型编号
     * 数组的字节块（每个元素 4 字节小端、按编号升序、去重，空集是长度
     * 为 0 的字节块；编号是类型键文本在字符串表里的编号），不是 JSON
     * 文本。
     */
    export struct AnalysisSlots_
    {
        struct OwnerKeyId
        {
            using _sqlpp_name_tag = AnalysisSlots_OwnerKeyId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct VarId
        {
            using _sqlpp_name_tag = AnalysisSlots_VarId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct TypeSet
        {
            using _sqlpp_name_tag = AnalysisSlots_TypeSet_tag;
            using data_type = ::sqlpp::blob;
            using has_default = std::false_type;
        };
        struct Confidence
        {
            using _sqlpp_name_tag = AnalysisSlots_Confidence_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct Source
        {
            using _sqlpp_name_tag = AnalysisSlots_Source_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct Reason
        {
            using _sqlpp_name_tag = AnalysisSlots_Reason_tag;
            using data_type = ::sqlpp::text;
            using has_default = std::true_type;
        };
        struct Truncated
        {
            using _sqlpp_name_tag = AnalysisSlots_Truncated_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::true_type;
        };
        struct Ver
        {
            using _sqlpp_name_tag = AnalysisSlots_Ver_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct AliasOwnerId
        {
            using _sqlpp_name_tag = AnalysisSlots_AliasOwnerId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::true_type;
        };
        struct AliasVarId
        {
            using _sqlpp_name_tag = AnalysisSlots_AliasVarId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::true_type;
        };
        struct RetOwnerId
        {
            using _sqlpp_name_tag = AnalysisSlots_RetOwnerId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::true_type;
        };
        struct RetVarId
        {
            using _sqlpp_name_tag = AnalysisSlots_RetVarId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::true_type;
        };
        SQLPP_CREATE_NAME_TAG_FOR_SQL_AND_CPP(analysis_slots, analysisSlots);
        template <typename T>
        using _table_columns = ::sqlpp::table_columns<
            T,
            OwnerKeyId,
            VarId,
            TypeSet,
            Confidence,
            Source,
            Reason,
            Truncated,
            Ver,
            AliasOwnerId,
            AliasVarId,
            RetOwnerId,
            RetVarId>;
        using _required_insert_columns = ::sqlpp::detail::type_set<
            ::sqlpp::column_t<::sqlpp::table_t<AnalysisSlots_>, OwnerKeyId>,
            ::sqlpp::column_t<::sqlpp::table_t<AnalysisSlots_>, VarId>,
            ::sqlpp::column_t<::sqlpp::table_t<AnalysisSlots_>, TypeSet>,
            ::sqlpp::column_t<::sqlpp::table_t<AnalysisSlots_>, Confidence>,
            ::sqlpp::column_t<::sqlpp::table_t<AnalysisSlots_>, Source>,
            ::sqlpp::column_t<::sqlpp::table_t<AnalysisSlots_>, Ver>>;
    };
    export using AnalysisSlots = ::sqlpp::table_t<AnalysisSlots_>;

    export struct PassthroughWrappers_WrapperKey_tag
    {
        SQLPP_NAME_TAG_GUTS(wrapper_key, wrapperKey);
    };
    export struct PassthroughWrappers_GetterKey_tag
    {
        SQLPP_NAME_TAG_GUTS(getter_key, getterKey);
    };
    export struct PassthroughWrappers_GetterName_tag
    {
        SQLPP_NAME_TAG_GUTS(getter_name, getterName);
    };
    export struct PassthroughWrappers_FileId_tag
    {
        SQLPP_NAME_TAG_GUTS(file_id, fileId);
    };
    export struct PassthroughWrappers_Line_tag
    {
        SQLPP_NAME_TAG_GUTS(line, line);
    };
    export struct PassthroughWrappers_ArgIndex_tag
    {
        SQLPP_NAME_TAG_GUTS(arg_index, argIndex);
    };

    /** @brief passthrough_wrappers 表列（schema v13，槽位基础设施）。 */
    export struct PassthroughWrappers_
    {
        struct WrapperKey
        {
            using _sqlpp_name_tag = PassthroughWrappers_WrapperKey_tag;
            using data_type = ::sqlpp::text;
            using has_default = std::false_type;
        };
        struct GetterKey
        {
            using _sqlpp_name_tag = PassthroughWrappers_GetterKey_tag;
            using data_type = ::sqlpp::text;
            using has_default = std::false_type;
        };
        struct GetterName
        {
            using _sqlpp_name_tag = PassthroughWrappers_GetterName_tag;
            using data_type = ::sqlpp::text;
            using has_default = std::false_type;
        };
        struct FileId
        {
            using _sqlpp_name_tag = PassthroughWrappers_FileId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct Line
        {
            using _sqlpp_name_tag = PassthroughWrappers_Line_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct ArgIndex
        {
            using _sqlpp_name_tag = PassthroughWrappers_ArgIndex_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        SQLPP_CREATE_NAME_TAG_FOR_SQL_AND_CPP(
            passthrough_wrappers,
            passthroughWrappers);
        template <typename T>
        using _table_columns = ::sqlpp::table_columns<
            T,
            WrapperKey,
            GetterKey,
            GetterName,
            FileId,
            Line,
            ArgIndex>;
        using _required_insert_columns = ::sqlpp::detail::type_set<
            ::sqlpp::
                column_t<::sqlpp::table_t<PassthroughWrappers_>, WrapperKey>,
            ::sqlpp::
                column_t<::sqlpp::table_t<PassthroughWrappers_>, GetterKey>,
            ::sqlpp::
                column_t<::sqlpp::table_t<PassthroughWrappers_>, GetterName>,
            ::sqlpp::column_t<::sqlpp::table_t<PassthroughWrappers_>, FileId>,
            ::sqlpp::column_t<::sqlpp::table_t<PassthroughWrappers_>, Line>,
            ::sqlpp::
                column_t<::sqlpp::table_t<PassthroughWrappers_>, ArgIndex>>;
    };
    export using PassthroughWrappers = ::sqlpp::table_t<PassthroughWrappers_>;

    export struct ExternalParamArgs_HostUsr_tag
    {
        SQLPP_NAME_TAG_GUTS(host_usr, hostUsr);
    };
    export struct ExternalParamArgs_ParamIndex_tag
    {
        SQLPP_NAME_TAG_GUTS(param_index, paramIndex);
    };
    export struct ExternalParamArgs_CallerKey_tag
    {
        SQLPP_NAME_TAG_GUTS(caller_key, callerKey);
    };
    export struct ExternalParamArgs_TargetKey_tag
    {
        SQLPP_NAME_TAG_GUTS(target_key, targetKey);
    };
    export struct ExternalParamArgs_FileId_tag
    {
        SQLPP_NAME_TAG_GUTS(file_id, fileId);
    };
    export struct ExternalParamArgs_Line_tag
    {
        SQLPP_NAME_TAG_GUTS(line, line);
    };
    export struct ExternalParamArgs_Col_tag
    {
        SQLPP_NAME_TAG_GUTS(col, col);
    };

    /** @brief external_param_args 表列（schema v15，实例桥传入侧）。 */
    export struct ExternalParamArgs_
    {
        struct HostUsr
        {
            using _sqlpp_name_tag = ExternalParamArgs_HostUsr_tag;
            using data_type = ::sqlpp::text;
            using has_default = std::false_type;
        };
        struct ParamIndex
        {
            using _sqlpp_name_tag = ExternalParamArgs_ParamIndex_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct CallerKey
        {
            using _sqlpp_name_tag = ExternalParamArgs_CallerKey_tag;
            using data_type = ::sqlpp::text;
            using has_default = std::false_type;
        };
        struct TargetKey
        {
            using _sqlpp_name_tag = ExternalParamArgs_TargetKey_tag;
            using data_type = ::sqlpp::text;
            using has_default = std::false_type;
        };
        struct FileId
        {
            using _sqlpp_name_tag = ExternalParamArgs_FileId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct Line
        {
            using _sqlpp_name_tag = ExternalParamArgs_Line_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct Col
        {
            using _sqlpp_name_tag = ExternalParamArgs_Col_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        SQLPP_CREATE_NAME_TAG_FOR_SQL_AND_CPP(
            external_param_args,
            externalParamArgs);
        template <typename T>
        using _table_columns = ::sqlpp::table_columns<
            T,
            HostUsr,
            ParamIndex,
            CallerKey,
            TargetKey,
            FileId,
            Line,
            Col>;
        using _required_insert_columns = ::sqlpp::detail::type_set<
            ::sqlpp::column_t<::sqlpp::table_t<ExternalParamArgs_>, HostUsr>,
            ::sqlpp::column_t<::sqlpp::table_t<ExternalParamArgs_>, ParamIndex>,
            ::sqlpp::column_t<::sqlpp::table_t<ExternalParamArgs_>, CallerKey>,
            ::sqlpp::column_t<::sqlpp::table_t<ExternalParamArgs_>, TargetKey>,
            ::sqlpp::column_t<::sqlpp::table_t<ExternalParamArgs_>, FileId>,
            ::sqlpp::column_t<::sqlpp::table_t<ExternalParamArgs_>, Line>,
            ::sqlpp::column_t<::sqlpp::table_t<ExternalParamArgs_>, Col>>;
    };
    export using ExternalParamArgs = ::sqlpp::table_t<ExternalParamArgs_>;

    export struct ExternalInvokes_HostUsr_tag
    {
        SQLPP_NAME_TAG_GUTS(host_usr, hostUsr);
    };
    export struct ExternalInvokes_ParamIndex_tag
    {
        SQLPP_NAME_TAG_GUTS(param_index, paramIndex);
    };
    export struct ExternalInvokes_FileId_tag
    {
        SQLPP_NAME_TAG_GUTS(file_id, fileId);
    };
    export struct ExternalInvokes_Line_tag
    {
        SQLPP_NAME_TAG_GUTS(line, line);
    };
    export struct ExternalInvokes_Col_tag
    {
        SQLPP_NAME_TAG_GUTS(col, col);
    };

    /** @brief external_invokes 表列（schema v15，实例桥体内调用侧）。 */
    export struct ExternalInvokes_
    {
        struct HostUsr
        {
            using _sqlpp_name_tag = ExternalInvokes_HostUsr_tag;
            using data_type = ::sqlpp::text;
            using has_default = std::false_type;
        };
        struct ParamIndex
        {
            using _sqlpp_name_tag = ExternalInvokes_ParamIndex_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct FileId
        {
            using _sqlpp_name_tag = ExternalInvokes_FileId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct Line
        {
            using _sqlpp_name_tag = ExternalInvokes_Line_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct Col
        {
            using _sqlpp_name_tag = ExternalInvokes_Col_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        SQLPP_CREATE_NAME_TAG_FOR_SQL_AND_CPP(
            external_invokes,
            externalInvokes);
        template <typename T>
        using _table_columns =
            ::sqlpp::table_columns<T, HostUsr, ParamIndex, FileId, Line, Col>;
        using _required_insert_columns = ::sqlpp::detail::type_set<
            ::sqlpp::column_t<::sqlpp::table_t<ExternalInvokes_>, HostUsr>,
            ::sqlpp::column_t<::sqlpp::table_t<ExternalInvokes_>, ParamIndex>,
            ::sqlpp::column_t<::sqlpp::table_t<ExternalInvokes_>, FileId>,
            ::sqlpp::column_t<::sqlpp::table_t<ExternalInvokes_>, Line>,
            ::sqlpp::column_t<::sqlpp::table_t<ExternalInvokes_>, Col>>;
    };
    export using ExternalInvokes = ::sqlpp::table_t<ExternalInvokes_>;

    export struct CallbackParamEvidence_EntryId_tag
    {
        SQLPP_NAME_TAG_GUTS(entry_id, entryId);
    };
    export struct CallbackParamEvidence_OwnerId_tag
    {
        SQLPP_NAME_TAG_GUTS(owner_id, ownerId);
    };
    export struct CallbackParamEvidence_InstUsr_tag
    {
        SQLPP_NAME_TAG_GUTS(inst_usr, instUsr);
    };
    export struct CallbackParamEvidence_ParamIndex_tag
    {
        SQLPP_NAME_TAG_GUTS(param_index, paramIndex);
    };
    export struct CallbackParamEvidence_Mode_tag
    {
        SQLPP_NAME_TAG_GUTS(mode, mode);
    };
    export struct CallbackParamEvidence_FileId_tag
    {
        SQLPP_NAME_TAG_GUTS(file_id, fileId);
    };
    export struct CallbackParamEvidence_Line_tag
    {
        SQLPP_NAME_TAG_GUTS(line, line);
    };
    export struct CallbackParamEvidence_Col_tag
    {
        SQLPP_NAME_TAG_GUTS(col, col);
    };
    export struct CallbackParamEvidence_RelatedKey_tag
    {
        SQLPP_NAME_TAG_GUTS(related_key, relatedKey);
    };
    export struct CallbackParamEvidence_RelatedParam_tag
    {
        SQLPP_NAME_TAG_GUTS(related_param, relatedParam);
    };
    export struct CallbackParamEvidence_RelatedInstUsr_tag
    {
        SQLPP_NAME_TAG_GUTS(related_inst_usr, relatedInstUsr);
    };

    /**
     * @brief callback_param_evidence 表列（schema v22，形参被存储或被转交的
     *        签名事实）。
     *
     * @internal 按贡献条目归属与替换（entry_id 外键级联）；owner_id 指向函数
     *           符号（死亡即级联删除）；inst_usr 是来源实例编号，空串表示非
     *           模板函数或模板模式体；file_id 指向证据站点所在文件（头文件
     *           证据按头文件清除）。related_key/related_param 只在转交目标可
     *           解析时有值，DDL 默认空串与 -1；related_inst_usr 是转交目标
     *           实例编号，非模板目标或未解析时为空串。主键同时包含来源实例
     *           与转交目标三元组。
     */
    export struct CallbackParamEvidence_
    {
        struct EntryId
        {
            using _sqlpp_name_tag = CallbackParamEvidence_EntryId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct OwnerId
        {
            using _sqlpp_name_tag = CallbackParamEvidence_OwnerId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct InstUsr
        {
            using _sqlpp_name_tag = CallbackParamEvidence_InstUsr_tag;
            using data_type = ::sqlpp::text;
            using has_default = std::true_type;
        };
        struct ParamIndex
        {
            using _sqlpp_name_tag = CallbackParamEvidence_ParamIndex_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct Mode
        {
            using _sqlpp_name_tag = CallbackParamEvidence_Mode_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct FileId
        {
            using _sqlpp_name_tag = CallbackParamEvidence_FileId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct Line
        {
            using _sqlpp_name_tag = CallbackParamEvidence_Line_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct Col
        {
            using _sqlpp_name_tag = CallbackParamEvidence_Col_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct RelatedKey
        {
            using _sqlpp_name_tag = CallbackParamEvidence_RelatedKey_tag;
            using data_type = ::sqlpp::text;
            using has_default = std::true_type;
        };
        struct RelatedParam
        {
            using _sqlpp_name_tag = CallbackParamEvidence_RelatedParam_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::true_type;
        };
        struct RelatedInstUsr
        {
            using _sqlpp_name_tag = CallbackParamEvidence_RelatedInstUsr_tag;
            using data_type = ::sqlpp::text;
            using has_default = std::true_type;
        };
        SQLPP_CREATE_NAME_TAG_FOR_SQL_AND_CPP(
            callback_param_evidence,
            callbackParamEvidence);
        template <typename T>
        using _table_columns = ::sqlpp::table_columns<
            T,
            EntryId,
            OwnerId,
            InstUsr,
            ParamIndex,
            Mode,
            FileId,
            Line,
            Col,
            RelatedKey,
            RelatedParam,
            RelatedInstUsr>;
        using _required_insert_columns = ::sqlpp::detail::type_set<
            ::sqlpp::
                column_t<::sqlpp::table_t<CallbackParamEvidence_>, EntryId>,
            ::sqlpp::
                column_t<::sqlpp::table_t<CallbackParamEvidence_>, OwnerId>,
            ::sqlpp::
                column_t<::sqlpp::table_t<CallbackParamEvidence_>, ParamIndex>,
            ::sqlpp::column_t<::sqlpp::table_t<CallbackParamEvidence_>, Mode>,
            ::sqlpp::column_t<::sqlpp::table_t<CallbackParamEvidence_>, FileId>,
            ::sqlpp::column_t<::sqlpp::table_t<CallbackParamEvidence_>, Line>,
            ::sqlpp::column_t<::sqlpp::table_t<CallbackParamEvidence_>, Col>>;
    };
    export using CallbackParamEvidence =
        ::sqlpp::table_t<CallbackParamEvidence_>;

    export struct CallbackHandoffSites_SrcId_tag
    {
        SQLPP_NAME_TAG_GUTS(src_id, srcId);
    };
    export struct CallbackHandoffSites_DstId_tag
    {
        SQLPP_NAME_TAG_GUTS(dst_id, dstId);
    };
    export struct CallbackHandoffSites_SiteFileId_tag
    {
        SQLPP_NAME_TAG_GUTS(site_file_id, siteFileId);
    };
    export struct CallbackHandoffSites_SiteLine_tag
    {
        SQLPP_NAME_TAG_GUTS(site_line, siteLine);
    };
    export struct CallbackHandoffSites_SiteCol_tag
    {
        SQLPP_NAME_TAG_GUTS(site_col, siteCol);
    };
    export struct CallbackHandoffSites_CalleeId_tag
    {
        SQLPP_NAME_TAG_GUTS(callee_id, calleeId);
    };
    export struct CallbackHandoffSites_ParamIndex_tag
    {
        SQLPP_NAME_TAG_GUTS(param_index, paramIndex);
    };
    export struct CallbackHandoffSites_InstUsr_tag
    {
        SQLPP_NAME_TAG_GUTS(inst_usr, instUsr);
    };
    export struct CallbackHandoffSites_SourceBits_tag
    {
        SQLPP_NAME_TAG_GUTS(source_bits, sourceBits);
    };

    /**
     * @brief callback_handoff_sites 表列（回调交付事实：站点粒度、主体粒度）。
     *
     * @internal 一行读作：调用者 src_id 在（site_file_id, site_line, site_col）
     *           这个调用点上，把目标 dst_id 交给了 callee_id 的第 param_index
     *           个形参，依据是主体 inst_usr 的来源位 source_bits。主键前四列
     *           就是 callback_reg 边的自然键，不引用自增的边编号；起点、目标、
     *           接收方外键到符号并级联，站点文件外键到文件并级联。
     */
    export struct CallbackHandoffSites_
    {
        struct SrcId
        {
            using _sqlpp_name_tag = CallbackHandoffSites_SrcId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct DstId
        {
            using _sqlpp_name_tag = CallbackHandoffSites_DstId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct SiteFileId
        {
            using _sqlpp_name_tag = CallbackHandoffSites_SiteFileId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct SiteLine
        {
            using _sqlpp_name_tag = CallbackHandoffSites_SiteLine_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct SiteCol
        {
            using _sqlpp_name_tag = CallbackHandoffSites_SiteCol_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct CalleeId
        {
            using _sqlpp_name_tag = CallbackHandoffSites_CalleeId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct ParamIndex
        {
            using _sqlpp_name_tag = CallbackHandoffSites_ParamIndex_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct InstUsr
        {
            using _sqlpp_name_tag = CallbackHandoffSites_InstUsr_tag;
            using data_type = ::sqlpp::text;
            using has_default = std::true_type;
        };
        struct SourceBits
        {
            using _sqlpp_name_tag = CallbackHandoffSites_SourceBits_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        SQLPP_CREATE_NAME_TAG_FOR_SQL_AND_CPP(
            callback_handoff_sites,
            callbackHandoffSites);
        template <typename T>
        using _table_columns = ::sqlpp::table_columns<
            T,
            SrcId,
            DstId,
            SiteFileId,
            SiteLine,
            SiteCol,
            CalleeId,
            ParamIndex,
            InstUsr,
            SourceBits>;
        using _required_insert_columns = ::sqlpp::detail::type_set<
            ::sqlpp::column_t<::sqlpp::table_t<CallbackHandoffSites_>, SrcId>,
            ::sqlpp::column_t<::sqlpp::table_t<CallbackHandoffSites_>, DstId>,
            ::sqlpp::
                column_t<::sqlpp::table_t<CallbackHandoffSites_>, SiteFileId>,
            ::sqlpp::
                column_t<::sqlpp::table_t<CallbackHandoffSites_>, SiteLine>,
            ::sqlpp::column_t<::sqlpp::table_t<CallbackHandoffSites_>, SiteCol>,
            ::sqlpp::
                column_t<::sqlpp::table_t<CallbackHandoffSites_>, CalleeId>,
            ::sqlpp::
                column_t<::sqlpp::table_t<CallbackHandoffSites_>, ParamIndex>,
            ::sqlpp::
                column_t<::sqlpp::table_t<CallbackHandoffSites_>, SourceBits>>;
    };
    export using CallbackHandoffSites = ::sqlpp::table_t<CallbackHandoffSites_>;

    export struct ContribEntries_EntryId_tag
    {
        SQLPP_NAME_TAG_GUTS(entry_id, entryId);
    };
    export struct ContribEntries_FileId_tag
    {
        SQLPP_NAME_TAG_GUTS(file_id, fileId);
    };
    export struct ContribEntries_CmdDigest_tag
    {
        SQLPP_NAME_TAG_GUTS(cmd_digest, cmdDigest);
    };

    /**
     * @brief 编译条目映射表（schema v20）：每个（文件，命令摘要）对一行，
     *        命令摘要文本只在这里存一份。
     *
     * @internal 条目身份与 fingerprints/failures 同款 (file_id,
     *           cmd_digest) 对。贡献登记表按条目编号引用本表，不再逐票
     *           复制摘要文本。同一对再出现时复用原有的行；文件行被删时
     *           映射行随外键级联删除，平时不回收。
     */
    export struct ContribEntries_
    {
        struct EntryId
        {
            using _sqlpp_name_tag = ContribEntries_EntryId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::true_type;
        };
        struct FileId
        {
            using _sqlpp_name_tag = ContribEntries_FileId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct CmdDigest
        {
            using _sqlpp_name_tag = ContribEntries_CmdDigest_tag;
            using data_type = ::sqlpp::text;
            using has_default = std::false_type;
        };
        SQLPP_CREATE_NAME_TAG_FOR_SQL_AND_CPP(contrib_entries, contribEntries);
        template <typename T>
        using _table_columns =
            ::sqlpp::table_columns<T, EntryId, FileId, CmdDigest>;
        using _required_insert_columns = ::sqlpp::detail::type_set<
            ::sqlpp::column_t<::sqlpp::table_t<ContribEntries_>, FileId>,
            ::sqlpp::column_t<::sqlpp::table_t<ContribEntries_>, CmdDigest>>;
    };
    export using ContribEntries = ::sqlpp::table_t<ContribEntries_>;

    export struct SymbolContributions_SymId_tag
    {
        SQLPP_NAME_TAG_GUTS(sym_id, symId);
    };
    export struct SymbolContributions_EntryId_tag
    {
        SQLPP_NAME_TAG_GUTS(entry_id, entryId);
    };

    /**
     * @brief 贡献登记表（schema v18，行生老病死记账制）：符号行 ×
     *        编译条目的一票一行。
     *
     * @internal 一票是 (sym_id, entry_id) 一行，条目经编号指向编译条目
     *           映射表——双编译条目天然两票（同文件两条目各一票），条目
     *           重解析后按差集撤票/续票，票数归零的符号行在 dispatch
     *           装载前删除（FK 级联清边/线索/站点）。PK 以 sym_id 开头
     *           服务归零仲裁的 EXISTS 探测；entry 辅助索引服务逐条目的
     *           旧票读取（差集撤票的输入）。
     */
    export struct SymbolContributions_
    {
        struct SymId
        {
            using _sqlpp_name_tag = SymbolContributions_SymId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        struct EntryId
        {
            using _sqlpp_name_tag = SymbolContributions_EntryId_tag;
            using data_type = ::sqlpp::integral;
            using has_default = std::false_type;
        };
        SQLPP_CREATE_NAME_TAG_FOR_SQL_AND_CPP(
            symbol_contributions,
            symbolContributions);
        template <typename T>
        using _table_columns = ::sqlpp::table_columns<T, SymId, EntryId>;
        using _required_insert_columns = ::sqlpp::detail::type_set<
            ::sqlpp::column_t<::sqlpp::table_t<SymbolContributions_>, SymId>,
            ::sqlpp::column_t<::sqlpp::table_t<SymbolContributions_>, EntryId>>;
    };
    export using SymbolContributions = ::sqlpp::table_t<SymbolContributions_>;

} // namespace cg::db::tab
// NOLINTEND(readability-identifier-naming)
