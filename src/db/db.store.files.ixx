/**
 * @module cg.db.store.files
 *
 * @brief 图存储门面分层继承链的文件层 GraphStoreFiles：files 行的幂等登记、路径
 *        文本缓存与查询、哈希与状态改写、指纹与失败记录、按文件清除。
 *
 * @internal
 * 图存储门面 cg.db.store 家族的单元。继承 cg.db.store.base。成员函数体与拆分前
 * 一字不改，只是类外定义的限定名从门面改成这一层。
 */
export module cg.db.store.files;

import std;
import cg.util;
import cg.db.schema;
export import cg.db.store.base;

namespace cg::db::store_detail
{
    /**
     * @brief 图存储门面的文件层：files 行的幂等登记、路径文本缓存与查询、哈希与
     *        状态改写、指纹与失败记录、按文件清除。
     *
     * @internal
     * 分层继承链的一层：链头 GraphStoreBase 在 cg.db.store.base，门面
     * GraphStore 在 cg.db.store。本层继承 GraphStoreBase，只放成员函数，调用只
     * 能从上层到下层；函数体与拆分前一字不改，只是类外定义的限定名从门面改成这
     * 一层的类名。
     */
    export class GraphStoreFiles : public GraphStoreBase
    {
    public:
        using GraphStoreBase::GraphStoreBase;

        /** @brief 对规范化路径文本幂等；新行以 pending 状态开始。 */
        auto upsert_file(std::string_view normalized_path) -> FileId;
        [[nodiscard]]
        auto file(FileId id) -> std::optional<FileRow>;
        /**
         * @brief FileId -> 规范化路径文本的缓存版查询（轻量投影配套）。
         *
         * @internal
         * 与 file() 的差别只在正向路径缓存：symbol_row 与批量投影每次物化
         * 都要路径文本，逐符号回查 files/str 是纯放大。只缓存命中（路径
         * 文本）；行不存在时不缓存、返回空。失效时机（细节写明）：
         * - erase_file：整缓存清空（行已删，任何残留都是悬空映射）；
         * - set_file_path：整缓存清空（该 id 的路径文本已改写）；
         * - upsert_file 不失效：它只按路径文本幂等新增行，新 id 不可能在
         *   缓存里，既有 id 的路径文本也不变；
         * - hash/status 等其余写不触碰路径列，无需失效。
         * 缓存挂在连接生命周期上（每 GraphStore 一份）。
         */
        [[nodiscard]]
        auto file_path(FileId id) -> std::optional<std::string>;
        /** @brief 按规范化路径文本查找而不创建行（文件从未被索引过时为
         * nullopt）。 */
        [[nodiscard]]
        auto find_file(std::string_view normalized_path)
            -> std::optional<FileRow>;
        void set_file_hash(FileId id, std::string_view sha256_hex);
        /**
         * @brief 把 files.content_hash 重置为 NULL。
         *
         * @internal
         * 之前已索引、后从磁盘消失的 main 保留其行（状态 Failed），但不得
         * 保留已不存在字节的哈希：同一棵树的全量重建从不写这种哈希（缺失
         * 的 main 从不被解析），且下一次运行的 stat 确认不得与已消失的
         * 内容比较。
         */
        void clear_file_hash(FileId id);
        /**
         * @brief 重写一条 files 行的路径文本（大小写不敏感文件系统上的
         *        大小写漂移）。
         *
         * @internal 行保留其 id，因此每个依赖方（符号、边站点、includes、
         * 指纹）都继续指向它。旧路径文本可以像任何退役键一样滞留在 str
         * 里（非语义）。
         */
        void set_file_path(FileId id, std::string_view normalized_path);
        void set_file_status(
            FileId                          id,
            cg::util::ParseStatus           status,
            int                             error_count,
            std::optional<std::string_view> last_error,
            std::optional<std::string_view> indexed_at);

        /**
         * @brief 对每个 (file, compile command) 对幂等：写下一次索引运行为
         *        该条目对照的 stat 身份。非 main 文件以 '' 作摘要。
         */
        void set_fingerprint(const FingerprintRow& fp);

        /**
         * @brief 丢弃一条指纹行（退役的命令摘要）。
         *
         * @internal
         * 同一组编译命令的全量重建数据库只持有各条目当前的摘要，因此增量
         * 运行必须抹掉摘要不再出现的行——命令变了、条目删了、或文件不再
         * 是翻译单元 main。
         */
        void erase_fingerprint(FileId file, std::string_view cmd_digest);

        /**
         * @brief 写入/刷新一条 (file, cmd_digest) 失败记录（schema v7）。
         *
         * @internal
         * 失败指纹是"该条目上次失败时的世界状态"：主文件内容、argv 摘要、
         * 引擎版本、模块 feed 代际、抽取根集与依赖闭包。下一次运行只在该
         * 状态仍成立时跳过重试。冲突路径拆成 insert-do-nothing + 按键
         * update（本 sqlpp23 pin 不支持 excluded.，且参数名字标签每语句
         * 只能出现一次）。级联：files 行删除时由外键带走。
         */
        void set_failure(const FailureRow& failure);
        /** @brief 删除一条失败记录（成功解析、或命令摘要退役）。 */
        void erase_failure(FileId file, std::string_view cmd_digest);

        /**
         * @brief 移除该文件的站点属主边、includes/imports 与派生数据行
         *        （线索/调用点/回调形参证据）——它们随本批 upsert 重写。
         *
         * @internal schema v18 起不再删除该文件上的符号行：键失配只是
         *           “本批新提取不再发射它”的事实，行生死由贡献票数仲裁
         *           （symbol_contributions 归零时在 dispatch 装载前删除）。
         *           删除顺序纪律（并发安全论证的一环）不变：本方法仍是
         *           “先删引用方”的单点，erase_file 删 files 行永远排在
         *           本方法之后。
         */
        void purge_file(FileId file);

        /**
         * @brief 按行 id 删除符号（终态确证真死的键行；引用方随外键
         *        级联消失——edges/call_sites/type_hints CASCADE、
         *        callee/method/static_type SET NULL、子成员 CASCADE）。
         *
         * @internal 行清除面（重写集逐文件 purge）够不到挂在未编辑
         *           文件上的死键（模板实例位：注册点在被删的使用处、
         *           实体挂在模板定义文件）——本入口是其显式删除半边；
         *           行不存在时是幂等空操作。
         */
        void erase_symbols(std::span<const SymId> ids);

        /**
         * @brief 整行移除一条 files 行（删除源码处理）：FK ON DELETE
         *        CASCADE 带走它的符号、站点属主边
         *        与 includes。
         */
        void erase_file(FileId file);
        // （删除顺序纪律见 purge_file 块注释：先 purge_file 清引用方，再
        //  erase_file 删被引用的 files 行；全库调用点均照此顺序，外键
        //  CASCADE 仅作残余兜底。）
    };

    auto GraphStoreFiles::upsert_file(std::string_view normalized_path)
        -> FileId
    {
        const StrId path_id = intern(normalized_path);
        auto&       ins = std::get<FILE_INSERT>(*impl_->st_);
        ins.parameters.pathId = path_id;
        const auto result = impl_->run(ins);
        if (result.affected_rows != 0)
        {
            return static_cast<FileId>(result.last_insert_id);
        }
        auto& sel = std::get<FILE_BY_PATH>(*impl_->st_);
        sel.parameters.pathId = path_id;
        auto   rows = impl_->run(sel);
        FileId found = 0;
        for (const auto& row : rows)
        {
            found = static_cast<FileId>(row.fileId);
        }
        if (found == 0)
        {
            throw std::runtime_error(
                "cg.db: files row disappeared between upsert and select");
        }
        return found;
    }

    auto GraphStoreFiles::file(FileId id) -> std::optional<FileRow>
    {
        auto& sel = std::get<FILE_BY_ID>(*impl_->st_);
        sel.parameters.fileId = id;
        auto                   rows = impl_->run(sel);
        std::optional<FileRow> out;
        for (const auto& row : rows)
        {
            FileRow hit;
            hit.id = static_cast<FileId>(row.fileId);
            hit.path = str_of(static_cast<StrId>(row.pathId));
            if (row.contentHash.has_value())
            {
                hit.content_hash = std::string{*row.contentHash};
            }
            hit.status = static_cast<cg::util::ParseStatus>(
                static_cast<int>(row.parseStatus));
            hit.error_count = static_cast<int>(row.errorCount);
            if (row.lastError.has_value())
            {
                hit.last_error = std::string{*row.lastError};
            }
            if (row.indexedAt.has_value())
            {
                hit.indexed_at = std::string{*row.indexedAt};
            }
            out = hit;
        }
        return out;
    }

    auto GraphStoreFiles::file_path(FileId id) -> std::optional<std::string>
    {
        if (const auto hit = file_path_cache_.find(id);
            hit != file_path_cache_.end())
        {
            return hit->second;
        }
        auto& sel = std::get<FILE_BY_ID>(*impl_->st_);
        sel.parameters.fileId = id;
        auto                 rows = impl_->run(sel);
        std::optional<StrId> path_id;
        for (const auto& row : rows)
        {
            path_id = static_cast<StrId>(row.pathId);
        }
        if (!path_id.has_value())
        {
            return std::nullopt;
        }
        // 命中才入缓存：悬空 id 的下次查询仍然直达库（不把负结果铸死）。
        std::string path = str_of(*path_id);
        file_path_cache_.emplace(id, path);
        return path;
    }

    auto GraphStoreFiles::find_file(std::string_view normalized_path)
        -> std::optional<FileRow>
    {
        const StrId path_id = find_str(normalized_path).value_or(0);
        if (path_id == 0)
        {
            return std::nullopt;
        }
        auto& sel = std::get<FILE_BY_PATH>(*impl_->st_);
        sel.parameters.pathId = path_id;
        auto   rows = impl_->run(sel);
        FileId found = 0;
        for (const auto& row : rows)
        {
            found = static_cast<FileId>(row.fileId);
        }
        if (found == 0)
        {
            return std::nullopt;
        }
        return file(found);
    }

    void GraphStoreFiles::set_file_hash(FileId id, std::string_view sha256_hex)
    {
        auto& upd = std::get<FILE_HASH>(*impl_->st_);
        upd.parameters.fileId = id;
        upd.parameters.contentHash = to_string_param(sha256_hex);
        impl_->run(upd);
    }

    void GraphStoreFiles::clear_file_hash(FileId id)
    {
        auto& upd = std::get<FILE_HASH>(*impl_->st_);
        upd.parameters.fileId = id;
        upd.parameters.contentHash = std::nullopt;
        impl_->run(upd);
    }

    void GraphStoreFiles::set_file_path(
        FileId           id,
        std::string_view normalized_path)
    {
        const StrId path_id = intern(normalized_path);
        auto&       upd = std::get<FILE_PATH>(*impl_->st_);
        upd.parameters.fileId = id;
        upd.parameters.pathId = path_id;
        impl_->run(upd);
        // 该 id 的路径文本已改写：路径缓存整体作废（失效规则见 file_path）。
        file_path_cache_.clear();
    }

    void GraphStoreFiles::set_file_status(
        FileId                          id,
        cg::util::ParseStatus           status,
        int                             error_count,
        std::optional<std::string_view> last_error,
        std::optional<std::string_view> indexed_at)
    {
        auto& upd = std::get<FILE_STATUS>(*impl_->st_);
        upd.parameters.fileId = id;
        upd.parameters.parseStatus =
            static_cast<std::int64_t>(static_cast<int>(status));
        upd.parameters.errorCount = error_count;
        upd.parameters.lastError = to_opt_string_param(last_error);
        upd.parameters.indexedAt = to_opt_string_param(indexed_at);
        impl_->run(upd);
    }

    void GraphStoreFiles::set_fingerprint(const FingerprintRow& fp)
    {
        auto& ins = std::get<FP_INSERT>(*impl_->st_);
        ins.parameters.fileId = fp.file_id;
        ins.parameters.mtimeNs = fp.mtime_ns;
        ins.parameters.sizeBytes = fp.size;
        ins.parameters.cmdDigest = to_string_param(fp.cmd_digest);
        if (impl_->run(ins).affected_rows != 0)
        {
            return;
        }
        auto& upd = std::get<FP_UPDATE>(*impl_->st_);
        upd.parameters.fileId = fp.file_id;
        upd.parameters.mtimeNs = fp.mtime_ns;
        upd.parameters.sizeBytes = fp.size;
        upd.parameters.cmdDigest = to_string_param(fp.cmd_digest);
        impl_->run(upd);
    }

    void GraphStoreFiles::erase_fingerprint(
        FileId           file,
        std::string_view cmd_digest)
    {
        auto& del = std::get<FP_DELETE>(*impl_->st_);
        del.parameters.fileId = file;
        del.parameters.cmdDigest = to_string_param(cmd_digest);
        impl_->run(del);
    }

    void GraphStoreFiles::set_failure(const FailureRow& failure)
    {
        auto& ins = std::get<FAIL_INSERT>(*impl_->st_);
        ins.parameters.fileId = failure.file_id;
        ins.parameters.cmdDigest = to_string_param(failure.cmd_digest);
        ins.parameters.contentHash = to_string_param(failure.content_hash);
        ins.parameters.mtimeNs = failure.mtime_ns;
        ins.parameters.sizeBytes = failure.size;
        ins.parameters.engineToken = to_string_param(failure.engine_token);
        ins.parameters.feedDigest = to_string_param(failure.feed_digest);
        ins.parameters.rootsDigest = to_string_param(failure.roots_digest);
        ins.parameters.failureClass = to_string_param(failure.failure_class);
        ins.parameters.failureText = to_string_param(failure.failure_text);
        ins.parameters.depsJson = to_string_param(failure.deps_json);
        ins.parameters.attempts = failure.attempts;
        ins.parameters.firstFailedAt = to_string_param(failure.first_failed_at);
        ins.parameters.lastFailedAt = to_string_param(failure.last_failed_at);
        ins.parameters.retryAfter = failure.retry_after;
        if (impl_->run(ins).affected_rows != 0)
        {
            return;
        }
        auto& upd = std::get<FAIL_UPDATE>(*impl_->st_);
        upd.parameters.fileId = failure.file_id;
        upd.parameters.cmdDigest = to_string_param(failure.cmd_digest);
        upd.parameters.contentHash = to_string_param(failure.content_hash);
        upd.parameters.mtimeNs = failure.mtime_ns;
        upd.parameters.sizeBytes = failure.size;
        upd.parameters.engineToken = to_string_param(failure.engine_token);
        upd.parameters.feedDigest = to_string_param(failure.feed_digest);
        upd.parameters.rootsDigest = to_string_param(failure.roots_digest);
        upd.parameters.failureClass = to_string_param(failure.failure_class);
        upd.parameters.failureText = to_string_param(failure.failure_text);
        upd.parameters.depsJson = to_string_param(failure.deps_json);
        upd.parameters.attempts = failure.attempts;
        upd.parameters.firstFailedAt = to_string_param(failure.first_failed_at);
        upd.parameters.lastFailedAt = to_string_param(failure.last_failed_at);
        upd.parameters.retryAfter = failure.retry_after;
        impl_->run(upd);
    }

    void GraphStoreFiles::erase_failure(
        FileId           file,
        std::string_view cmd_digest)
    {
        auto& del = std::get<FAIL_DELETE>(*impl_->st_);
        del.parameters.fileId = file;
        del.parameters.cmdDigest = to_string_param(cmd_digest);
        impl_->run(del);
    }

    void GraphStoreFiles::purge_file(FileId file)
    {
        // 行生死仲裁收敛：该文件上的符号行生死由贡献票数仲裁——键失配
        // 只说明“本批新提取不再发射它”，行的删除发生在票数归零时
        // （erase_symbols，dispatch 装载前）。此处只清“按文件替换”的
        // 派生行（站点边/包含/导入/线索/调用点），它们随本批 upsert
        // 重写。
        {
            auto& del = std::get<DEL_EDGES_SITE>(*impl_->st_);
            del.parameters.siteFileId = file;
            impl_->run(del);
        }
        {
            auto& del = std::get<DEL_INCLUDES>(*impl_->st_);
            del.parameters.fileId = file;
            impl_->run(del);
        }
        {
            auto& del = std::get<DEL_IMPORTS>(*impl_->st_);
            del.parameters.fileId = file;
            impl_->run(del);
        }
        // schema v10 派生数据：线索与调用点严格按拥有文件替换。
        {
            auto& del = std::get<HINT_DELETE_FILE>(*impl_->st_);
            del.parameters.fileId = file;
            impl_->run(del);
        }
        {
            auto& del = std::get<SITE_DELETE_FILE>(*impl_->st_);
            del.parameters.fileId = file;
            impl_->run(del);
        }
        {
            auto& del = std::get<CBP_DELETE_FILE>(*impl_->st_);
            del.parameters.fileId = file;
            impl_->run(del);
        }
        // 回调交付事实与回调注册边同生同灭：站点文件重写时边已按站点文件
        // 清掉，事实行同样按站点文件清掉，不留“有事实无边”的残留。
        {
            auto& del = std::get<CHO_DELETE_SITE_FILE>(*impl_->st_);
            del.parameters.siteFileId = file;
            impl_->run(del);
        }
    }

    void GraphStoreFiles::erase_symbols(std::span<const SymId> ids)
    {
        if (ids.empty())
        {
            return;
        }
        auto& del = std::get<DEL_SYM_BY_ID>(*impl_->st_);
        for (const SymId id : ids)
        {
            del.parameters.symId = id;
            impl_->run(del);
        }
    }

    void GraphStoreFiles::erase_file(FileId file)
    {
        auto& del = std::get<DEL_FILE>(*impl_->st_);
        del.parameters.fileId = file;
        impl_->run(del);
        // 行已删除：路径缓存整体作废（失效规则见 file_path 的文档块）。
        file_path_cache_.clear();
    }

} // namespace cg::db::store_detail
