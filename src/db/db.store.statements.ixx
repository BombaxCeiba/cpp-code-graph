module;
#include <sqlite3.h>

/**
 * @module cg.db.store.statements
 *
 * @brief 预编译语句表：语句下标枚举、按表族分段的六个语句构造函数、拼装函数、语
 *        句元组别名与护栏断言，以及连接配置的组装。
 *
 * @internal
 * 图存储门面 cg.db.store 家族的细节层单元。语句表是私有实现结构
 * store_detail::Impl 的底座，单独立件是因为它整体是 sqlpp23 预编译语句的模板实
 * 例化、体量最大。
 *
 * @internal
 * 全局模块片段包含 <sqlite3.h>：连接配置用到 SQLITE_OPEN_* 宏旗标，宏不跨模块边
 * 界，哪个单元用到就自己包含。
 */
export module cg.db.store.statements;

import std;
import cg.util.cstd;
import sqlpp23.core;
import sqlpp23.sqlite3;
import cg.db.tables;

namespace
{
    /**
     * @brief 让 std::format 一族在本单元的第一次实例化落在这段常量的初始化上。
     *
     * @internal clang 23.1.5 配 libc++ 时，本单元去掉这段常量，前端就在实例化
     *           std::format 一族的格式串检查模板（basic_format_string 的
     *           构造函数与 __handles_）时访问违例：崩在文件末尾的延迟实例化里，
     *           由 sqlpp23 语句模板连带实例化到 std::format；发布配置下重编两次
     *           结果相同；带上这段常量就通过。哪些单元会触发，规律没有查清，
     *           这里只记实测到的事实。
     *
     *           这段常量抢在一切使用之前，把 std::format 一族在本单元的
     *           第一次实例化固定成一次最简单的直接使用。升级 clang 之后可以
     *           去掉试编，不崩就删。
     */
    [[maybe_unused]]
    inline const std::string FORMAT_WARMUP_TEXT =
        std::format("{} {} {} {} {}", "a", std::string("b"), 1, 2.5, 'c');
} // namespace

namespace cg::db::store_detail
{
    /** @brief 预编译语句元组的下标（见 make_statements）。 */
    export enum St : std::uint8_t
    {
        INTERN,            // insert str，冲突 do nothing，返回 id
        STR_BY_S,          // select id from str where s = ?
        STR_BY_ID,         // select s from str where id = ?
        FILE_INSERT,       // insert files(path_id)，冲突 do nothing
        FILE_BY_PATH,      // select file_id from files where path_id = ?
        FILE_HASH_BY_PATH, // select content_hash from files where path_id =
                           // ?
        FILE_STATUS, // update files set parse_status, ... where file_id = ?
        FILE_HASH,   // update files set content_hash where file_id = ?
        FILE_PATH,   // update files set path_id where file_id = ?
        SYM_INSERT,  // insert symbols(...)，冲突 do nothing
        SYM_BY_KEY, // select sym_id, flags from symbols where unique_key_id = ?
        SYM_REFRESH,             // update symbols set ... where sym_id = ?
        SYM_REFRESH_KEEP_PARAMS, // update symbols set ...（保留
                                 // param_types）where sym_id = ?
        EDGE_INSERT,             // insert edges(...)，冲突 do nothing
        EDGE_BY_KEY,    // select edge_id, attrs from edges where site key = ?
        EDGE_BUMP,      // update edges set occurrences += ?, attrs = ? where
                        // edge_id = ?
        INCLUDE_INSERT, // insert includes(...)，冲突 do nothing
        IMPORT_INSERT,  // insert imports(...)，冲突 do nothing
        DEL_EDGES_SITE, // delete from edges where site_file_id = ?
        DEL_INCLUDES,   // delete from includes where file_id = ?
        DEL_IMPORTS,    // delete from imports where file_id = ?
        DEL_FILE,       // delete from files where file_id = ?（FK 级联）
        KEYS_BY_FILE,   // select unique_key_id from symbols where file_id = ?
        SYM_BY_ID,      // select * from symbols where sym_id = ?
        FILE_BY_ID,     // select * from files where file_id = ?
        FP_INSERT,      // insert fingerprints(...)，冲突 do nothing
        FP_UPDATE,      // update fingerprints set ... where file_id = ?
        FP_DELETE,   // delete from fingerprints where (file_id, cmd_digest) =
                     // ?
        FAIL_INSERT, // insert failures(...)，冲突 do nothing
        FAIL_UPDATE, // update failures set ... where (file_id, cmd_digest)
                     // = ?
        FAIL_DELETE, // delete from failures where (file_id, cmd_digest) = ?
        PENDING_INSERT,   // insert pending_updates(path)，冲突 do nothing
        PENDING_SELECT,   // select path from pending_updates order by path
        PENDING_DELETE,   // delete from pending_updates where path =
                          // ?（批后按覆盖集清除）
        CLAIM_BY_ID,      // select holder, lease_until from update_claim where
                          // id
        CLAIM_HEARTBEAT,  // update update_claim set lease_until where
                          // id+holder
        CLAIM_RELEASE,    // delete from update_claim where id = 1 and holder =
                          // ?
        HINT_INSERT,      // insert type_hints，冲突 do nothing
        HINT_DELETE_FILE, // delete from type_hints where file_id = ?
        SITE_INSERT,      // insert call_sites，冲突 do nothing
        SITE_BY_KEY,      // select site_id, receiver_static, receiver_types,
                          // callee_external from call_sites where 唯一键
        SITE_DELETE_FILE, // delete from call_sites where file_id = ?
        SITE_REFRESH,     // update call_sites 解析结果列 where site_id
        SITE_UPDATE_STATIC,   // update call_sites 静态与接收者类型集合 where
                              // site_id
        SITE_UPDATE_EXTERNAL, // update call_sites 被调是否界外 where site_id
        EDGE_DELETE_TYPE,     // delete from edges where type_id = ?
        EDGE_DELETE_VD_FILE,  // delete from edges where type_id=7 and
                              // site_file_id=?
        EDGE_DELETE_VD_SITE,  // delete from edges where type_id=7 and
                              // (src,site_file,site_line)=?
        EDGE_DELETE_EXACT, // delete from edges where (src,dst,type,file,line)=?
        SLOT_INSERT,       // insert analysis_slots（类型集绑定字节
                           // 块），冲突 do nothing
        SLOT_UPDATE,       // update analysis_slots 全列 where
                           // (owner_key_id, var_id)
        SLOT_SELECT_ALL,   // select * from analysis_slots，确定序
        SLOT_DELETE_ALL,   // delete from analysis_slots
        SLOT_DELETE_KEY,   // delete from analysis_slots where
                           // (owner_key_id, var_id) = ?
        PTW_INSERT,        // insert passthrough_wrappers，冲突 do nothing
        PTW_SELECT_ALL,    // select * from passthrough_wrappers，确定序
        EPA_INSERT,        // insert external_param_args，冲突 do nothing
        EPA_SELECT_ALL,    // select * from external_param_args，确定序
        EVI_INSERT,        // insert external_invokes，冲突 do nothing
        EVI_SELECT_ALL,    // select * from external_invokes，确定序
        CBP_DELETE_FILE,   // delete from callback_param_evidence where file_id
                           // = ?
        CHO_DELETE_SITE_FILE, // delete from callback_handoff_sites where
                              // site_file_id = ?
        EDGES_FROM_AGG,       // select dst,type,sum,min,max,max where src group
                              // by
        EDGES_TO_AGG,  // select src,type,sum,min,max,max where dst group by
        EDGES_OF_OUT,  // select * from edges where src = ? and type = ?
        EDGES_OF_IN,   // select * from edges where dst = ? and type = ?
        DEL_SYM_BY_ID, // delete from symbols where sym_id = ?
        CONTRIB_ENTRY_INSERT, // insert contrib_entries，冲突 do nothing
        CONTRIB_ENTRY_OF_KEY, // select entry_id from contrib_entries
                              // where (file_id, cmd_digest) = ?
        CONTRIB_INSERT,       // insert symbol_contributions，冲突 do nothing
        CONTRIB_OF_ENTRY,     // select sym_id from symbol_contributions where
                              // entry_id = ? order by sym_id
        CONTRIB_OF_FILE,      // select sym_id：连接条目映射表取该文件全部
                              // 条目的票，order by sym_id
        CONTRIB_DEL_ONE,      // delete from symbol_contributions where
                              // (sym_id, entry_id) = ?
        CONTRIB_DEL_ENTRY,    // delete from symbol_contributions where
                              // entry_id = ?
        CONTRIB_DEL_FILE,     // delete from symbol_contributions where
                              // entry_id 属于该文件的条目
        CONTRIB_EXISTS,       // select 1 from symbol_contributions where sym_id
                              // = ? limit 1
        CONTRIB_VOTERS_OF_SYM, // select file_id, cmd_digest：连接条目映射表
                               // 取给该符号投票的全部条目，order by file_id
        COUNT,                 // 语句计数哨兵
    };

    /**
     * @brief 一次性构建全部预编译语句。
     *
     * 写路径的每个热 SQL 形状一条语句。
     *
     * @internal
     * 本 sqlpp23 pin 的一个上游限制塑造了缓存形态：不存在 `excluded.`
     * 限定符，且参数的名字标签每条语句只能出现一次，因此冲突路径需要
     * 重绑同值的 upsert 被拆开：insert-on-conflict-do-nothing（冲突表现为
     * affected_rows == 0）加一个按键或 id 的 select/refresh。各段形状：
     * - 驻留：新鲜插入报告新 rowid；冲突（DO NOTHING）报告零受影响行
     *   → 回退 select。
     * - 边站点 upsert 与符号 upsert 同样拆分：新鲜行报告新 rowid；冲突
     *   （DO NOTHING）落到按键 select 与 upsert_edge 中的出现次数递增。
     * - 指纹 upsert 与其它 upsert 同拆分形态：新鲜行报告 rowid；冲突落到
     *   按 (file, digest) 对键控的 update。cmdDigest 只在 WHERE 子句绑定
     *   ——名字标签每语句一次，而摘要是键、从不是被改列。
     * - 实时协调（schema v6，多进程队列租约协议）。入队是 INSERT .. DO
     *   NOTHING：同一 path 的并发入队是同一份工作，主键静默去重。
     * - sqlite3 连接器自家的 insert_into 构建的语句带 on_conflict 子句；
     *   core 的不带。
     * 更早的形态曾把边 upsert 作为一条未预编译的
     * INSERT..ON CONFLICT..DO UPDATE..RETURNING 语句运行——上游预编译
     * RETURNING 编不过——它每条边都重新解析 SQL 文本、在语料尺度上主导了
     * store 阶段；现在是与符号相同的预编译拆分形态。
     */
    export auto str_and_file_statements(sqlpp::sqlite3::connection& db)
    {
        using sqlpp::delete_from;
        using sqlpp::parameter;
        using sqlpp::select;
        using sqlpp::update;

        const tab::Str   str{};
        const tab::Files f{};

        return std::make_tuple(
            db.prepare(
                sqlpp::sqlite3::insert_into(str)
                    .set(str.s = parameter(str.s))
                    .on_conflict(str.s)
                    .do_nothing()),
            db.prepare(
                select(str.id).from(str).where(str.s == parameter(str.s))),
            db.prepare(
                select(str.s).from(str).where(str.id == parameter(str.id))),
            db.prepare(
                sqlpp::sqlite3::insert_into(f)
                    .set(f.pathId = parameter(f.pathId))
                    .on_conflict(f.pathId)
                    .do_nothing()),
            db.prepare(select(f.fileId).from(f).where(
                f.pathId == parameter(f.pathId))),
            db.prepare(select(f.contentHash)
                           .from(f)
                           .where(f.pathId == parameter(f.pathId))),
            db.prepare(update(f)
                           .set(
                               f.parseStatus = parameter(f.parseStatus),
                               f.errorCount = parameter(f.errorCount),
                               f.lastError = parameter(f.lastError),
                               f.indexedAt = parameter(f.indexedAt))
                           .where(f.fileId == parameter(f.fileId))),
            db.prepare(update(f)
                           .set(f.contentHash = parameter(f.contentHash))
                           .where(f.fileId == parameter(f.fileId))),
            db.prepare(update(f)
                           .set(f.pathId = parameter(f.pathId))
                           .where(f.fileId == parameter(f.fileId))));
    }

    export auto symbol_edge_import_statements(sqlpp::sqlite3::connection& db)
    {
        using sqlpp::delete_from;
        using sqlpp::parameter;
        using sqlpp::select;
        using sqlpp::update;

        const tab::Symbols  s{};
        const tab::Edges    e{};
        const tab::Includes inc{};
        const tab::Imports  imp{};

        return std::make_tuple(
            db.prepare(
                sqlpp::sqlite3::insert_into(s)
                    .set(
                        s.uniqueKeyId = parameter(s.uniqueKeyId),
                        s.kindId = parameter(s.kindId),
                        s.nameId = parameter(s.nameId),
                        s.nsId = parameter(s.nsId),
                        s.sigHash = parameter(s.sigHash),
                        s.fileId = parameter(s.fileId),
                        s.line = parameter(s.line),
                        s.col = parameter(s.col),
                        s.parentId = parameter(s.parentId),
                        s.flags = parameter(s.flags),
                        s.paramTypes = parameter(s.paramTypes),
                        s.templateParams = parameter(s.templateParams))
                    .on_conflict(s.uniqueKeyId)
                    .do_nothing()),
            db.prepare(select(s.symId, s.flags)
                           .from(s)
                           .where(s.uniqueKeyId == parameter(s.uniqueKeyId))),
            db.prepare(update(s)
                           .set(
                               s.kindId = parameter(s.kindId),
                               s.nameId = parameter(s.nameId),
                               s.nsId = parameter(s.nsId),
                               s.sigHash = parameter(s.sigHash),
                               s.fileId = parameter(s.fileId),
                               s.line = parameter(s.line),
                               s.col = parameter(s.col),
                               s.parentId = parameter(s.parentId),
                               s.flags = parameter(s.flags),
                               s.paramTypes = parameter(s.paramTypes),
                               s.templateParams = parameter(s.templateParams))
                           .where(s.symId == parameter(s.symId))),
            db.prepare(update(s)
                           .set(
                               s.kindId = parameter(s.kindId),
                               s.nameId = parameter(s.nameId),
                               s.nsId = parameter(s.nsId),
                               s.sigHash = parameter(s.sigHash),
                               s.fileId = parameter(s.fileId),
                               s.line = parameter(s.line),
                               s.col = parameter(s.col),
                               s.parentId = parameter(s.parentId),
                               s.flags = parameter(s.flags),
                               s.templateParams = parameter(s.templateParams))
                           .where(s.symId == parameter(s.symId))),
            db.prepare(
                sqlpp::sqlite3::insert_into(e)
                    .set(
                        e.srcId = parameter(e.srcId),
                        e.dstId = parameter(e.dstId),
                        e.typeId = parameter(e.typeId),
                        e.siteFileId = parameter(e.siteFileId),
                        e.siteLine = parameter(e.siteLine),
                        e.attrs = parameter(e.attrs),
                        e.confidence = parameter(e.confidence),
                        e.occurrences = parameter(e.occurrences))
                    .on_conflict(
                        e.srcId,
                        e.dstId,
                        e.typeId,
                        e.siteFileId,
                        e.siteLine)
                    .do_nothing()),
            db.prepare(select(e.edgeId, e.attrs)
                           .from(e)
                           .where(
                               e.srcId == parameter(e.srcId)
                               and e.dstId == parameter(e.dstId)
                               and e.typeId == parameter(e.typeId)
                               and e.siteFileId == parameter(e.siteFileId)
                               and e.siteLine == parameter(e.siteLine))),
            db.prepare(update(e)
                           .set(
                               e.occurrences =
                                   e.occurrences + parameter(e.occurrences),
                               e.attrs = parameter(e.attrs))
                           .where(e.edgeId == parameter(e.edgeId))),
            db.prepare(
                sqlpp::sqlite3::insert_into(inc)
                    .set(
                        inc.fileId = parameter(inc.fileId),
                        inc.targetId = parameter(inc.targetId),
                        inc.line = parameter(inc.line),
                        inc.angled = parameter(inc.angled))
                    .on_conflict(inc.fileId, inc.targetId, inc.line)
                    .do_nothing()),
            db.prepare(
                sqlpp::sqlite3::insert_into(imp)
                    .set(
                        imp.fileId = parameter(imp.fileId),
                        imp.moduleId = parameter(imp.moduleId),
                        imp.line = parameter(imp.line))
                    .on_conflict(imp.fileId, imp.moduleId, imp.line)
                    .do_nothing()));
    }

    export auto purge_fingerprint_failure_statements(
        sqlpp::sqlite3::connection& db)
    {
        using sqlpp::delete_from;
        using sqlpp::parameter;
        using sqlpp::select;
        using sqlpp::update;

        const tab::Edges        e{};
        const tab::Includes     inc{};
        const tab::Imports      imp{};
        const tab::Files        f{};
        const tab::Symbols      s{};
        const tab::Fingerprints fp{};
        const tab::Failures     fl{};

        return std::make_tuple(
            db.prepare(
                delete_from(e).where(e.siteFileId == parameter(e.siteFileId))),
            db.prepare(
                delete_from(inc).where(inc.fileId == parameter(inc.fileId))),
            db.prepare(
                delete_from(imp).where(imp.fileId == parameter(imp.fileId))),
            db.prepare(delete_from(f).where(f.fileId == parameter(f.fileId))),
            db.prepare(select(s.uniqueKeyId)
                           .from(s)
                           .where(s.fileId == parameter(s.fileId))),
            db.prepare(
                sqlpp::select(sqlpp::all_of(s))
                    .from(s)
                    .where(s.symId == parameter(s.symId))),
            db.prepare(
                sqlpp::select(sqlpp::all_of(f))
                    .from(f)
                    .where(f.fileId == parameter(f.fileId))),
            db.prepare(
                sqlpp::sqlite3::insert_into(fp)
                    .set(
                        fp.fileId = parameter(fp.fileId),
                        fp.mtimeNs = parameter(fp.mtimeNs),
                        fp.sizeBytes = parameter(fp.sizeBytes),
                        fp.cmdDigest = parameter(fp.cmdDigest))
                    .on_conflict(fp.fileId, fp.cmdDigest)
                    .do_nothing()),
            db.prepare(update(fp)
                           .set(
                               fp.mtimeNs = parameter(fp.mtimeNs),
                               fp.sizeBytes = parameter(fp.sizeBytes))
                           .where(
                               fp.fileId == parameter(fp.fileId)
                               and fp.cmdDigest == parameter(fp.cmdDigest))),
            db.prepare(delete_from(fp).where(
                fp.fileId == parameter(fp.fileId)
                and fp.cmdDigest == parameter(fp.cmdDigest))),
            db.prepare(
                sqlpp::sqlite3::insert_into(fl)
                    .set(
                        fl.fileId = parameter(fl.fileId),
                        fl.cmdDigest = parameter(fl.cmdDigest),
                        fl.contentHash = parameter(fl.contentHash),
                        fl.mtimeNs = parameter(fl.mtimeNs),
                        fl.sizeBytes = parameter(fl.sizeBytes),
                        fl.engineToken = parameter(fl.engineToken),
                        fl.feedDigest = parameter(fl.feedDigest),
                        fl.rootsDigest = parameter(fl.rootsDigest),
                        fl.failureClass = parameter(fl.failureClass),
                        fl.failureText = parameter(fl.failureText),
                        fl.depsJson = parameter(fl.depsJson),
                        fl.attempts = parameter(fl.attempts),
                        fl.firstFailedAt = parameter(fl.firstFailedAt),
                        fl.lastFailedAt = parameter(fl.lastFailedAt),
                        fl.retryAfter = parameter(fl.retryAfter))
                    .on_conflict(fl.fileId, fl.cmdDigest)
                    .do_nothing()),
            db.prepare(update(fl)
                           .set(
                               fl.contentHash = parameter(fl.contentHash),
                               fl.mtimeNs = parameter(fl.mtimeNs),
                               fl.sizeBytes = parameter(fl.sizeBytes),
                               fl.engineToken = parameter(fl.engineToken),
                               fl.feedDigest = parameter(fl.feedDigest),
                               fl.rootsDigest = parameter(fl.rootsDigest),
                               fl.failureClass = parameter(fl.failureClass),
                               fl.failureText = parameter(fl.failureText),
                               fl.depsJson = parameter(fl.depsJson),
                               fl.attempts = parameter(fl.attempts),
                               fl.firstFailedAt = parameter(fl.firstFailedAt),
                               fl.lastFailedAt = parameter(fl.lastFailedAt),
                               fl.retryAfter = parameter(fl.retryAfter))
                           .where(
                               fl.fileId == parameter(fl.fileId)
                               and fl.cmdDigest == parameter(fl.cmdDigest))),
            db.prepare(delete_from(fl).where(
                fl.fileId == parameter(fl.fileId)
                and fl.cmdDigest == parameter(fl.cmdDigest))));
    }

    export auto lease_site_statements(sqlpp::sqlite3::connection& db)
    {
        using sqlpp::delete_from;
        using sqlpp::parameter;
        using sqlpp::select;
        using sqlpp::update;

        const tab::PendingUpdates pu{};
        const tab::UpdateClaim    c{};
        const tab::TypeHints      th{};
        const tab::CallSites      cs{};
        const tab::Edges          e{};

        return std::make_tuple(
            db.prepare(
                sqlpp::sqlite3::insert_into(pu)
                    .set(pu.path = parameter(pu.path))
                    .on_conflict(pu.path)
                    .do_nothing()),
            db.prepare(sqlpp::select(pu.path).from(pu).order_by(pu.path.asc())),
            db.prepare(delete_from(pu).where(pu.path == parameter(pu.path))),
            db.prepare(select(c.holder, c.leaseUntil)
                           .from(c)
                           .where(c.id == parameter(c.id))),
            db.prepare(update(c)
                           .set(c.leaseUntil = parameter(c.leaseUntil))
                           .where(
                               c.id == parameter(c.id)
                               and c.holder == parameter(c.holder))),
            db.prepare(delete_from(c).where(
                c.id == parameter(c.id) and c.holder == parameter(c.holder))),
            db.prepare(
                sqlpp::sqlite3::insert_into(th)
                    .set(
                        th.ownerId = parameter(th.ownerId),
                        th.varId = parameter(th.varId),
                        th.fileId = parameter(th.fileId),
                        th.line = parameter(th.line),
                        th.col = parameter(th.col),
                        th.typeSet = parameter(th.typeSet),
                        th.source = parameter(th.source),
                        th.confidence = parameter(th.confidence),
                        th.fallbackReason = parameter(th.fallbackReason),
                        th.paramIndex = parameter(th.paramIndex),
                        th.relatedVar = parameter(th.relatedVar),
                        th.relatedKeyId = parameter(th.relatedKeyId))
                    .on_conflict(
                        th.ownerId,
                        th.fileId,
                        th.line,
                        th.col,
                        th.varId,
                        th.source)
                    .do_nothing()),
            db.prepare(
                delete_from(th).where(th.fileId == parameter(th.fileId))),
            db.prepare(
                sqlpp::sqlite3::insert_into(cs)
                    .set(
                        cs.callerId = parameter(cs.callerId),
                        cs.calleeId = parameter(cs.calleeId),
                        cs.calleeKey = parameter(cs.calleeKey),
                        cs.calleeName = parameter(cs.calleeName),
                        cs.calleeNs = parameter(cs.calleeNs),
                        cs.calleeParent = parameter(cs.calleeParent),
                        cs.calleeSig = parameter(cs.calleeSig),
                        cs.calleeConst = parameter(cs.calleeConst),
                        cs.methodId = parameter(cs.methodId),
                        cs.methodKey = parameter(cs.methodKey),
                        cs.isVirtual = parameter(cs.isVirtual),
                        cs.qualified = parameter(cs.qualified),
                        cs.indirect = parameter(cs.indirect),
                        cs.receiverName = parameter(cs.receiverName),
                        cs.receiverIsThis = parameter(cs.receiverIsThis),
                        cs.receiverOwnerKey = parameter(cs.receiverOwnerKey),
                        cs.staticTypeId = parameter(cs.staticTypeId),
                        cs.fileId = parameter(cs.fileId),
                        cs.line = parameter(cs.line),
                        cs.col = parameter(cs.col),
                        cs.argTypes = parameter(cs.argTypes),
                        cs.argVars = parameter(cs.argVars),
                        cs.argCallKeys = parameter(cs.argCallKeys),
                        cs.argTargets = parameter(cs.argTargets),
                        cs.receiverTypes = parameter(cs.receiverTypes),
                        cs.receiverStatic = parameter(cs.receiverStatic),
                        cs.calleeResolved = parameter(cs.calleeResolved),
                        cs.resolved = parameter(cs.resolved),
                        cs.confidence = parameter(cs.confidence),
                        cs.candidates = parameter(cs.candidates),
                        cs.fallbackReason = parameter(cs.fallbackReason),
                        cs.calleeUsr = parameter(cs.calleeUsr),
                        cs.calleeExpr = parameter(cs.calleeExpr),
                        cs.calleeParam = parameter(cs.calleeParam),
                        cs.calleeExternal = parameter(cs.calleeExternal))
                    .on_conflict(
                        cs.callerId,
                        cs.fileId,
                        cs.line,
                        cs.col,
                        cs.calleeKey,
                        cs.isVirtual,
                        cs.indirect)
                    .do_nothing()),
            db.prepare(select(
                           cs.siteId,
                           cs.receiverStatic,
                           cs.receiverTypes,
                           cs.calleeExternal)
                           .from(cs)
                           .where(
                               cs.callerId == parameter(cs.callerId)
                               and cs.fileId == parameter(cs.fileId)
                               and cs.line == parameter(cs.line)
                               and cs.col == parameter(cs.col)
                               and cs.calleeKey == parameter(cs.calleeKey)
                               and cs.isVirtual == parameter(cs.isVirtual)
                               and cs.indirect == parameter(cs.indirect))),
            db.prepare(
                delete_from(cs).where(cs.fileId == parameter(cs.fileId))),
            db.prepare(update(cs)
                           .set(
                               cs.calleeId = parameter(cs.calleeId),
                               cs.methodId = parameter(cs.methodId),
                               cs.methodKey = parameter(cs.methodKey),
                               cs.staticTypeId = parameter(cs.staticTypeId),
                               cs.receiverTypes = parameter(cs.receiverTypes),
                               cs.calleeResolved = parameter(cs.calleeResolved),
                               cs.resolved = parameter(cs.resolved),
                               cs.confidence = parameter(cs.confidence),
                               cs.candidates = parameter(cs.candidates),
                               cs.fallbackReason = parameter(cs.fallbackReason))
                           .where(cs.siteId == parameter(cs.siteId))),
            db.prepare(update(cs)
                           .set(
                               cs.receiverStatic = parameter(cs.receiverStatic),
                               cs.receiverTypes = parameter(cs.receiverTypes))
                           .where(cs.siteId == parameter(cs.siteId))),
            db.prepare(
                update(cs)
                    .set(cs.calleeExternal = parameter(cs.calleeExternal))
                    .where(cs.siteId == parameter(cs.siteId))),
            db.prepare(delete_from(e).where(e.typeId == parameter(e.typeId))),
            db.prepare(delete_from(e).where(
                e.typeId == parameter(e.typeId)
                and e.siteFileId == parameter(e.siteFileId))),
            db.prepare(delete_from(e).where(
                e.typeId == parameter(e.typeId)
                and e.srcId == parameter(e.srcId)
                and e.siteFileId == parameter(e.siteFileId)
                and e.siteLine == parameter(e.siteLine))),
            db.prepare(delete_from(e).where(
                e.srcId == parameter(e.srcId) and e.dstId == parameter(e.dstId)
                and e.typeId == parameter(e.typeId)
                and e.siteFileId == parameter(e.siteFileId)
                and e.siteLine == parameter(e.siteLine))));
    }

    export auto payload_slot_statements(sqlpp::sqlite3::connection& db)
    {
        using sqlpp::delete_from;
        using sqlpp::parameter;
        using sqlpp::select;
        using sqlpp::update;

        const tab::AnalysisSlots         asl{};
        const tab::PassthroughWrappers   ptw{};
        const tab::ExternalParamArgs     epa{};
        const tab::ExternalInvokes       evi{};
        const tab::CallbackParamEvidence cpe{};
        const tab::CallbackHandoffSites  cho{};

        return std::make_tuple(
            db.prepare(
                sqlpp::sqlite3::insert_into(asl)
                    .set(
                        asl.ownerKeyId = parameter(asl.ownerKeyId),
                        asl.varId = parameter(asl.varId),
                        asl.typeSet = parameter(asl.typeSet),
                        asl.confidence = parameter(asl.confidence),
                        asl.source = parameter(asl.source),
                        asl.reason = parameter(asl.reason),
                        asl.truncated = parameter(asl.truncated),
                        asl.ver = parameter(asl.ver),
                        asl.aliasOwnerId = parameter(asl.aliasOwnerId),
                        asl.aliasVarId = parameter(asl.aliasVarId),
                        asl.retOwnerId = parameter(asl.retOwnerId),
                        asl.retVarId = parameter(asl.retVarId))
                    .on_conflict(asl.ownerKeyId, asl.varId)
                    .do_nothing()),
            db.prepare(update(asl)
                           .set(
                               asl.typeSet = parameter(asl.typeSet),
                               asl.confidence = parameter(asl.confidence),
                               asl.source = parameter(asl.source),
                               asl.reason = parameter(asl.reason),
                               asl.truncated = parameter(asl.truncated),
                               asl.ver = parameter(asl.ver),
                               asl.aliasOwnerId = parameter(asl.aliasOwnerId),
                               asl.aliasVarId = parameter(asl.aliasVarId),
                               asl.retOwnerId = parameter(asl.retOwnerId),
                               asl.retVarId = parameter(asl.retVarId))
                           .where(
                               asl.ownerKeyId == parameter(asl.ownerKeyId)
                               and asl.varId == parameter(asl.varId))),
            db.prepare(
                sqlpp::select(sqlpp::all_of(asl))
                    .from(asl)
                    .order_by(asl.ownerKeyId.asc(), asl.varId.asc())),
            db.prepare(delete_from(asl)),
            db.prepare(delete_from(asl).where(
                asl.ownerKeyId == parameter(asl.ownerKeyId)
                and asl.varId == parameter(asl.varId))),
            db.prepare(
                sqlpp::sqlite3::insert_into(ptw)
                    .set(
                        ptw.wrapperKey = parameter(ptw.wrapperKey),
                        ptw.getterKey = parameter(ptw.getterKey),
                        ptw.getterName = parameter(ptw.getterName),
                        ptw.fileId = parameter(ptw.fileId),
                        ptw.line = parameter(ptw.line),
                        ptw.argIndex = parameter(ptw.argIndex))
                    .on_conflict(ptw.wrapperKey, ptw.getterKey)
                    .do_nothing()),
            db.prepare(
                sqlpp::select(sqlpp::all_of(ptw))
                    .from(ptw)
                    .order_by(ptw.wrapperKey.asc(), ptw.getterKey.asc())),
            db.prepare(
                sqlpp::sqlite3::insert_into(epa)
                    .set(
                        epa.hostUsr = parameter(epa.hostUsr),
                        epa.paramIndex = parameter(epa.paramIndex),
                        epa.callerKey = parameter(epa.callerKey),
                        epa.targetKey = parameter(epa.targetKey),
                        epa.fileId = parameter(epa.fileId),
                        epa.line = parameter(epa.line),
                        epa.col = parameter(epa.col))
                    .on_conflict(
                        epa.hostUsr,
                        epa.paramIndex,
                        epa.fileId,
                        epa.line,
                        epa.col)
                    .do_nothing()),
            db.prepare(
                sqlpp::select(sqlpp::all_of(epa))
                    .from(epa)
                    .order_by(
                        epa.hostUsr.asc(),
                        epa.paramIndex.asc(),
                        epa.fileId.asc(),
                        epa.line.asc())),
            db.prepare(
                sqlpp::sqlite3::insert_into(evi)
                    .set(
                        evi.hostUsr = parameter(evi.hostUsr),
                        evi.paramIndex = parameter(evi.paramIndex),
                        evi.fileId = parameter(evi.fileId),
                        evi.line = parameter(evi.line),
                        evi.col = parameter(evi.col))
                    .on_conflict(
                        evi.hostUsr,
                        evi.paramIndex,
                        evi.fileId,
                        evi.line,
                        evi.col)
                    .do_nothing()),
            db.prepare(
                sqlpp::select(sqlpp::all_of(evi))
                    .from(evi)
                    .order_by(
                        evi.hostUsr.asc(),
                        evi.paramIndex.asc(),
                        evi.fileId.asc(),
                        evi.line.asc())),
            db.prepare(
                delete_from(cpe).where(cpe.fileId == parameter(cpe.fileId))),
            db.prepare(delete_from(cho).where(
                cho.siteFileId == parameter(cho.siteFileId))));
    }

    export auto aggregate_contrib_statements(sqlpp::sqlite3::connection& db)
    {
        using sqlpp::delete_from;
        using sqlpp::parameter;
        using sqlpp::select;
        using sqlpp::update;

        const tab::Edges               e{};
        const tab::Symbols             s{};
        const tab::ContribEntries      ce{};
        const tab::SymbolContributions sc{};

        // 读侧聚合：类型过滤不上 SQL——(dst,type) 分组各自独立
        // 聚合，调用方按类型集丢组与 WHERE 过滤逐位等价，语句形状保持
        // 单参数（预编译表只收固定形状）。
        return std::make_tuple(
            db.prepare(
                sqlpp::select(
                    e.dstId,
                    e.typeId,
                    sqlpp::sum(e.occurrences).as(tab::occ_sum),
                    sqlpp::min(e.siteLine).as(tab::site_min),
                    sqlpp::max(e.confidence).as(tab::max_conf),
                    sqlpp::max(e.attrs).as(tab::max_attrs))
                    .from(e)
                    .where(e.srcId == parameter(e.srcId))
                    .group_by(e.dstId, e.typeId)),
            db.prepare(
                sqlpp::select(
                    e.srcId,
                    e.typeId,
                    sqlpp::sum(e.occurrences).as(tab::occ_sum),
                    sqlpp::min(e.siteLine).as(tab::site_min),
                    sqlpp::max(e.confidence).as(tab::max_conf),
                    sqlpp::max(e.attrs).as(tab::max_attrs))
                    .from(e)
                    .where(e.dstId == parameter(e.dstId))
                    .group_by(e.srcId, e.typeId)),
            db.prepare(
                sqlpp::select(sqlpp::all_of(e))
                    .from(e)
                    .where(
                        e.srcId == parameter(e.srcId)
                        and e.typeId == parameter(e.typeId))),
            db.prepare(
                sqlpp::select(sqlpp::all_of(e))
                    .from(e)
                    .where(
                        e.dstId == parameter(e.dstId)
                        and e.typeId == parameter(e.typeId))),
            db.prepare(delete_from(s).where(s.symId == parameter(s.symId))),

            // 条目映射（schema v20）：（文件，命令摘要）第一次插票
            // 时建行，冲突表现为零受影响行，落到按键 select。
            db.prepare(
                sqlpp::sqlite3::insert_into(ce)
                    .set(
                        ce.fileId = parameter(ce.fileId),
                        ce.cmdDigest = parameter(ce.cmdDigest))
                    .on_conflict(ce.fileId, ce.cmdDigest)
                    .do_nothing()),
            db.prepare(
                sqlpp::select(ce.entryId)
                    .from(ce)
                    .where(
                        ce.fileId == parameter(ce.fileId)
                        and ce.cmdDigest == parameter(ce.cmdDigest))),

            // 贡献登记（schema v18 行生老病死记账制）：投票幂等、
            // 撤票按全键、条目/文件整撤配套旧票读取（差集撤票的
            // 输入面）、归零仲裁的 EXISTS 探测走 PK 前缀、按符号
            // 反查投票条目（连接映射表取条目身份，主文件升序，
            // 覆盖末日对账的判死依据）。一票是（符号，条目编号）
            // 一行，条目身份经映射表换算。
            db.prepare(
                sqlpp::sqlite3::insert_into(sc)
                    .set(
                        sc.symId = parameter(sc.symId),
                        sc.entryId = parameter(sc.entryId))
                    .on_conflict(sc.symId, sc.entryId)
                    .do_nothing()),
            db.prepare(
                sqlpp::select(sc.symId)
                    .from(sc)
                    .where(sc.entryId == parameter(sc.entryId))
                    .order_by(sc.symId.asc())),
            db.prepare(
                sqlpp::select(sc.symId)
                    .from(sc.join(ce).on(sc.entryId == ce.entryId))
                    .where(ce.fileId == parameter(ce.fileId))
                    .order_by(sc.symId.asc())),
            db.prepare(
                sqlpp::delete_from(sc).where(
                    sc.symId == parameter(sc.symId)
                    and sc.entryId == parameter(sc.entryId))),
            db.prepare(
                sqlpp::delete_from(sc).where(
                    sc.entryId == parameter(sc.entryId))),
            db.prepare(
                sqlpp::delete_from(sc).where(sc.entryId.in(
                    sqlpp::select(ce.entryId)
                        .from(ce)
                        .where(ce.fileId == parameter(ce.fileId))))),
            db.prepare(
                sqlpp::select(sc.symId)
                    .from(sc)
                    .where(sc.symId == parameter(sc.symId))
                    .limit(1)),
            db.prepare(
                sqlpp::select(ce.fileId, ce.cmdDigest)
                    .from(sc.join(ce).on(sc.entryId == ce.entryId))
                    .where(sc.symId == parameter(sc.symId))
                    .order_by(ce.fileId.asc())));
    }

    export auto make_statements(sqlpp::sqlite3::connection& db)
    {
        return std::tuple_cat(
            str_and_file_statements(db),
            symbol_edge_import_statements(db),
            purge_fingerprint_failure_statements(db),
            lease_site_statements(db),
            payload_slot_statements(db),
            aggregate_contrib_statements(db));
    }

    export using Statements =
        decltype(make_statements(std::declval<sqlpp::sqlite3::connection&>()));

    /** @brief 语句枚举与语句元组同长（增删语句两侧必须同步的护栏）。 */
    static_assert(
        std::tuple_size_v<Statements> == static_cast<std::size_t>(COUNT));

    export auto make_config(std::string_view path)
        -> std::shared_ptr<sqlpp::sqlite3::connection_config>
    {
        auto cfg = std::make_shared<sqlpp::sqlite3::connection_config>();
        cfg->path_to_database = std::string{path};
        cfg->flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
        // 性能排查钩子：CCG_SQL_TRACE 置位时把语句活动记到 stderr——动态
        // 语句记 Preparing（每次执行一条）、预编译语句记 resetting（每次
        // 执行一条），两者之和即 SQLite 往返数；默认关闭，零行为影响。
        if (cg::util::cstd::get_env("CCG_SQL_TRACE").has_value())
        {
            cfg->debug = sqlpp::debug_logger(
                {sqlpp::log_category::statement},
                [](sqlpp::log_category, const std::string& msg)
                { std::println(std::cerr, "SQL {}", msg); });
        }
        return cfg;
    }
} // namespace cg::db::store_detail
