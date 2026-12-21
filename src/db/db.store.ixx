/**
 * @module cg.db.store
 *
 * @brief GraphStore：数据库连接的唯一拥有者，进程内经由它写图数据。本单元是门
 *        面：类本身只剩裸 SQL 执行与连接接缝两个成员，其余能力沿分层继承链来自
 *        cg.db.store.base 及其上的各层。
 *
 * @internal
 * 门面是一条分层继承链的最上层，对外只有 GraphStore 这一个类名。链头
 * GraphStoreBase（cg.db.store.base）持有数据成员、事务守卫 Tx 与连接引导，其上
 * 每层一个接口单元、只放成员函数并继承下一层：文件登记、符号与边、类型线索、未
 * 解析调用、分析载荷、回调事实、贡献登记、旁路缓存、租约与协调事件；调用只能
 * 从上层到下层。
 *
 * @internal
 * 整条链另管三处整数化的落库细节：线索表与槽终态表的文本列（变量名、关联键、属
 * 主）在类型线索层与分析载荷层驻留成字符串表编号，类型集列的字节块与类型编号的
 * 互查（编号来自字符串表，类型线索层），以及贡献登记按条目编号记账（条目身份
 * （文件，命令摘要）只在条目映射表存一份，贡献登记层）。
 *
 * @internal
 * 语句表（cg.db.store.statements）与私有实现结构（cg.db.store.core）在细节命名
 * 空间 cg::db::store_detail 里，链上各类也定义在这个命名空间里。事务 RAII 守卫
 * UpdateClaimGuard 与门面同在 cg::db。
 *
 * @internal
 * 本单元的全局模块片段不包含任何头：门面自己的代码不直接调 sqlite 接口、不用
 * 宏；哪个单元的代码里写了 sqlite3_xxx 或 SQLITE_XXX，哪个单元就在自己的全局模
 * 块片段里包含 <sqlite3.h>。
 */
export module cg.db.store;

import std;
import sqlpp23.core;
import sqlpp23.sqlite3;
export import cg.db.store.lease;

namespace cg::db
{
    /**
     * @brief 图存储门面：进程内数据库连接的唯一拥有者，分层继承链的最上层。打
     *        开、PRAGMA、DDL 引导与版本守卫、预编译语句缓存、字符串驻留、
     *        files/symbols/edges/includes 的幂等 upsert、按文件清除与事务 RAII
     *        守卫都沿继承链来自 cg.db.store.base 及其上的各层；本类自己只有裸
     *        SQL 执行与连接接缝两个成员。
     *
     * @internal
     * 结果循环的不变式（必须跑到完成）见链头类 GraphStoreBase 的类说明，它约束
     * 链上每一层的成员函数。
     */
    export class GraphStore : public store_detail::GraphStoreLease
    {
    public:
        /// 透传下一层的构造函数；门面经整条链拿到同一个打开入口。
        using store_detail::GraphStoreLease::GraphStoreLease;

        /**
         * @brief 运行一条裸 SQL 语句（测试模拟 schema 漂移：删表、戳字典）。
         *
         * @internal 与 conn() 相同的接缝哲学，但不向导入方暴露连接类型。
         */
        void exec(std::string_view sql);

        /**
         * @internal 仅供 cg.db.query 与 cg.analysis.external 使用的内部接缝：前
         *           者的查询模块在连接上执行类型化语句，后者在连接上删除旧的
         *           source=External 类型线索行。这是 GraphStore 接口上唯一的
         *           sqlpp23 类型。
         */
        auto conn() -> sqlpp::sqlite3::connection&;
    };

    void GraphStore::exec(std::string_view sql) { impl_->run(sql); }

    auto GraphStore::conn() -> sqlpp::sqlite3::connection&
    {
        return impl_->db_;
    }

    /**
     * @brief RAII 声明释放（实时协调协议）。
     *
     * @internal 原定义在 cg.cli.update；全量索引的提交段租约（分段认领
     * + 事务内心跳 + 排队）复用同一协议后下沉 db 层，cli.update 改为
     * 引用（行为零变化）。析构函数删除声明行——但只删本持有者拥有的行
     * （release_update 按持有者匹配），故运行中途租约过期被偷走的声明
     * 绝不会删掉偷取者的声明。不可拷贝不可移动：每个声明恰一个拥有者。
     * 析构的守卫方式与 ~Tx 的 ROLLBACK（db.store.base.ixx）和 BulkCacheRestore
     * （graph.build.ixx）完全一致：析构也会在引擎批次异常退栈时运行，若
     * 该失败把连接留在持久错误状态（盘满、I/O 错误），无守卫的释放会从
     * 析构二次抛出并终止进程。垂死持有者留下的声明按普通方式回收：租约
     * 到期、下一个更新者偷走。
     */
    export class UpdateClaimGuard
    {
    public:
        UpdateClaimGuard(GraphStore& store, std::string holder)
            : store_(store), holder_(std::move(holder))
        {
        }
        ~UpdateClaimGuard()
        {
            try
            {
                (void)store_.release_update(holder_);
            }
            catch (...)
            {
            }
        }
        UpdateClaimGuard(const UpdateClaimGuard&) = delete;
        UpdateClaimGuard& operator=(const UpdateClaimGuard&) = delete;
        UpdateClaimGuard(UpdateClaimGuard&&) = delete;
        UpdateClaimGuard& operator=(UpdateClaimGuard&&) = delete;

    private:
        GraphStore& store_;
        std::string holder_;
    };
} // namespace cg::db
