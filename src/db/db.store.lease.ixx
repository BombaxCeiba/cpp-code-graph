module;
#include <sqlite3.h>

/**
 * @module cg.db.store.lease
 *
 * @brief 图存储门面分层继承链的租约层 GraphStoreLease：更新队列的入队、声明、窃
 *        取、心跳、出队与快照，以及协调事件审计；协调事件共用的三个原生语句辅助
 *        也在本单元。
 *
 * @internal
 * 图存储门面 cg.db.store 家族的单元。继承 cg.db.store.sidecaches。成员函数体与
 * 拆分前一字不改，只是类外定义的限定名从门面改成这一层。
 *
 * @internal
 * 协调事件函数被租约函数在同一事务内调用，所以与租约同层。
 *
 * @internal
 * 全局模块片段包含 <sqlite3.h>：审计语句直接调 sqlite 接口、用 SQLITE_* 宏。
 */
export module cg.db.store.lease;

import std;
import cg.util;
import cg.util.cstd;
import sqlpp23.core;
import sqlpp23.sqlite3;
import cg.db.schema;
import cg.db.tables;
export import cg.db.store.sidecaches;

namespace cg::db::store_detail
{
    /// coord_events 写侧的文本绑定：空 string_view 的 data() 可为
    /// nullptr（会绑成 NULL，撞上 NOT NULL 列），一律回退空串。
    export void bind_coord_text(
        sqlite3_stmt*    stmt,
        int              idx,
        std::string_view text)
    {
        const char* data = text.data() == nullptr ? "" : text.data();
        sqlite3_bind_text(
            stmt,
            idx,
            data,
            static_cast<int>(text.size()),
            SQLITE_TRANSIENT);
    }

    /// coord_events 读侧的列文本（NULL 列回空串）。
    export [[nodiscard]]
    auto coord_column_text(sqlite3_stmt* stmt, int col) -> std::string
    {
        const unsigned char* text = sqlite3_column_text(stmt, col);
        return text == nullptr
                   ? std::string{}
                   : std::string{reinterpret_cast<const char*>(text)};
    }

    /**
     * @brief 从声明持有者记号里取出 pid；不是本格式时返回 0。
     *
     * @internal
     * 记号由 cg.db.schema 的 update_claim_token 生成，完整形状
     * `ccg-update:pid:<digits>:t<ticks>`（前缀常量 claim_token_prefix 与
     * 生成函数都在 schema，格式单点）；这里只认这个形状（逐位解析，
     * 溢出即放弃），任何别的字符串——测试用的手写占位记号——都返回 0，
     * 表示 "无 pid 信息"，调用方退回纯租约判定。随细节命名空间导出：它是
     * 存储细节与持有者记号之间唯一的格式耦合点，只供声明、窃取、快照
     * 与孤儿接管的几个函数使用。
     */
    export [[nodiscard]]
    auto holder_pid(std::string_view holder) -> std::int64_t
    {
        constexpr std::string_view prefix = cg::db::claim_token_prefix;
        if (!holder.starts_with(prefix))
        {
            return 0;
        }
        std::int64_t      pid = 0;
        std::size_t       i = prefix.size();
        const std::size_t digits = i;
        while (i < holder.size() && holder[i] >= '0' && holder[i] <= '9')
        {
            pid = pid * 10 + (holder[i] - '0');
            if (pid > 4'000'000'000LL)
            {
                return 0; // 非 pid 形状：宁可当无信息，也绝不误判
            }
            ++i;
        }
        if (i == digits || i >= holder.size() || holder[i] != ':')
        {
            return 0;
        }
        return pid;
    }

    /**
     * @brief 图存储门面的租约层：更新队列的入队、声明、窃取、心跳、出队与快照，
     *        以及协调事件审计。
     *
     * @internal
     * 分层继承链的一层：链头 GraphStoreBase 在 cg.db.store.base，门面
     * GraphStore 在 cg.db.store。本层继承 GraphStoreSideCaches，只放成员函数，
     * 调用只能从上层到下层；函数体与拆分前一字不改，只是类外定义的限定名从门面
     * 改成这一层的类名。
     */
    export class GraphStoreLease : public GraphStoreSideCaches
    {
    public:
        using GraphStoreSideCaches::GraphStoreSideCaches;

        /**
         * @brief ENQUEUE：一个短事务插入每条规范化路径（INSERT .. DO
         *        NOTHING——表的主键对同一文件的并发入队去重）。尊重忙
         *        超时。
         */
        void enqueue_pending(std::span<const std::string> paths);

        /**
         * @brief CLAIM：一个短 IMMEDIATE 事务。
         *
         * @return 本连接插入/刷新了单例声明行（lease_until = now +
         *         lease_ms）时为 true——要么此前无声明、要么前一个租约
         *         已过期或持有进程已死而被窃取（崩溃自愈）；存在存活声明
         *         时为 false：工作由持有者或更晚的事件覆盖，调用方立即
         *         以 0 退出。
         *
         * @internal
         * `now` 在 BEGIN IMMEDIATE 等待之后采样：事务可能已在
         * busy_timeout 里排在长写者后面，等待前的时间戳会把等待【期间】
         * 过期的租约判成仍存活——保守（把窃取推迟到下一事件）但可避免；
         * 行一旦可原子读取，由新鲜时钟判定。存活判定在时间戳之上加一层
         * 持有者 pid 探活：宿主超时杀死更新进程时，析构守卫来不及删行，
         * 租约仍是未来时间戳；只按 lease_until 判活会使后续所有事件都
         * 只入队然后退出。探活只作否定判断（见 process_alive 的纪律），
         * 无 pid 的记号（测试/手写）退回纯租约语义。探测在提交任何东西
         * 之前完全消费：中途弃置的结果会挂住其语句，带活跃语句的 COMMIT
         * 以 busy 失败（symbol_row 的第一阶段规则，同一病灶）。至多一行
         * 存在（id = 1 主键）。存活声明分支：读在 IMMEDIATE 事务内进行，
         * 没有写者能在此决定之前塞进新声明。声明行的插入是罕见的字面值
         * 写（set_meta 形态）：每库一行，从不热。
         */
        [[nodiscard]]
        auto claim_update(std::int64_t lease_ms, std::string_view holder)
            -> bool;

        /**
         * @brief STEAL（写命令专用）：一个短 IMMEDIATE 事务，**无条件**把
         *        单例声明行改写为本持有者（holder + lease_until = now +
         *        lease_ms）。
         *
         * 与 claim_update 的关系：写侧语义完全相同（改 holder 与
         * lease_until 两列），唯一差别是触发方——claim_update 只在
         * 「无声明 / 租约已过期 / 持有进程已死」时才落笔（被动偷取），
         * 本方法连「活声明」也照偷（主动偷取）。写命令（`ccg index` /
         * `ccg msbuild` 的索引尾部）用它在一开始就接管协调权：常驻的
         * 增量持有者随后在下一个心跳点（批间 peek / 批内事务心跳 / 批后
         * 出队）看到自己的行已被改写而优雅让位，多写者并存的窗口被压到
         * 「对方在飞批收尾」一段（配合提交段删除纪律与陈旧 id 复活兜底）。
         *
         * @return 被改写前的旧行（holder, lease_until)；此前无声明行时为
         *         nullopt。只作诊断报告（"从谁手里接管"），活性判定从不
         *         依赖它。
         *
         * @param audit_detail 顶替活声明时随 steal 审计行落库的 detail
         *        JSON（调用方掌握 takeover 租约的记账上下文）；空则记
         *        一个最小摘要。顶替过期/空行的接管不写 steal 审计。
         *
         * @internal 与 claim_update 同走 INSERT .. ON CONFLICT DO UPDATE 的
         * 单点写形态；`now` 同样在 BEGIN IMMEDIATE 等待之后采样。BEGIN
         * IMMEDIATE 撞上并发写者（在飞批的写锁）按调用方武装的 busy
         * 超时抛出，由调用方的退避重试循环承接——本方法自身不重试。
         * steal 审计与偷取写同一事务提交（偷取成功=审计在；偷取回滚=
         * 什么都没发生，无需审计）。
         */
        [[nodiscard]]
        auto steal_update(
            std::int64_t     lease_ms,
            std::string_view holder,
            std::string_view audit_detail = {})
            -> std::optional<std::pair<std::string, std::int64_t>>;

        /**
         * @brief PEEK + HEARTBEAT：一个短 IMMEDIATE 事务，刷新持有者的
         *        租约并读取 pending_updates，**不删除任何行**。
         *
         * @return files 为空 = 队列已收敛（释放并退出）；claim_lost =
         *         声明在运行中被窃（自己的租约中途过期）——循环停止，
         *         窃取者拥有队列。
         *
         * @internal
         * 心跳先行：运行中被窃的声明（自己的租约中途过期）不得继续处理
         * 窃取者的队列。peek 与清除分离是"不丢更新"的核心：批运行期间
         * 的新编辑仍留在队列里（同路径的再次入队被主键折叠），批次完成
         * 后由 clear_covered 只删除"覆盖集内且内容哈希与批前快照相同"
         * 的路径——内容再变的条目保留给下一批。
         */
        [[nodiscard]]
        auto peek_pending(std::int64_t lease_ms, std::string_view holder)
            -> PendingPeek;

        /**
         * @brief 批后出队：按 PendingClearInput 的判定规则删除队列行
         *        （一个短 IMMEDIATE 事务）。
         *
         * @param entries 批后出队的待判定输入（覆盖集与批前快照哈希）。
         * @param lease_ms 心跳租约时长；为 0 表示不心跳。
         * @param current_hash 在事务内按需重算某路径的当前内容哈希；与
         *        批前快照比较，调用方不再在事务外预计算。
         * @param holder 非空时在同一事务内先心跳租约；声明已被窃则放弃
         *        本次出队（返回 0），由新持有者拥有队列。
         * @return 实际删除的行数（并发入队折叠成同一行，删除数不超过
         *         entries 数；同一事务内复核后重新入队的行不计入）。
         *
         * @internal
         * 只由 update 持有者在批次完成后调用。删除条件见
         * PendingClearInput 的块注释：未跟踪一律删除；覆盖、快照哈希
         * 与当前哈希一致、且 files.content_hash 无记录或等于该哈希
         * （封住批内 edit→revert 的残余窗口；无记录不构成反证，避免
         * 持有者循环永不收敛）才删除；其余保留给下一批。空输入是
         * 合法无操作。
         * 判定用的事务内重算 + 删除后复核 + 立即重新入队封住"哈希读取
         * 与 DELETE 之间发生编辑"的窗口（见实现注释）。哈希回调在
         * IMMEDIATE 事务持有期内调用，故整个判定-删除序列是一个原子
         * 决策，不会跨租约/跨批次。
         */
        template <typename Hash>
        auto clear_covered(
            std::span<const PendingClearInput> entries,
            Hash&&                             current_hash,
            std::string_view                   holder = {},
            std::int64_t                       lease_ms = 0) -> std::size_t;

        /**
         * @brief 释放声明——但只删我们自己那行（WHERE holder = ?），因此
         *        运行中过期并被窃的租约无法删除窃取者的声明。
         *
         * @return 行原本属于我们且已删除时为 true。
         */
        auto release_update(std::string_view holder) -> bool;

        /**
         * @brief 在**调用方已打开的事务内**续自己的租约（HEARTBEAT）。
         *
         * 供全量索引的提交段使用：那是一个单一大写事务（BEGIN IMMEDIATE
         * 到 COMMIT），SQLite 无嵌套事务、跨连接的 IMMEDIATE 心跳又被
         * 自己的写锁挡死，peek_pending 的"短事务心跳"模式在里面不可用
         * ——但同连接同事务再执行一条已预编译的 UPDATE 是合法的，这就是
         * 唯一能在提交段内在途续期的接缝。
         *
         * @return false（匹配零行）= 声明已被窃（自己的租约中途过期），
         *         调用方必须放弃本次提交（ROLLBACK）——窃取者拥有队列。
         *
         * @internal 与 peek_pending 的心跳完全同款判定（CLAIM_HEARTBEAT
         * 语句，UPDATE .. WHERE id+holder）：被窃后匹配零行，绝不改写
         * 窃取者的行。刻意不开自己的事务、不做节流——节流是调用方按
         * wall clock 的职责（提交段每 ~60s 一次即可）。
         */
        auto heartbeat_in_tx(std::string_view holder, std::int64_t lease_ms)
            -> bool;

        /**
         * @brief 解析期租约心跳（KEEPALIVE）：自足的短 IMMEDIATE 事务内
         *        续自己的租约，不读不写任何业务表。
         *
         * 供全量索引/引擎批的**解析段**使用：那一段只读、不持锁、耗时
         * 以分钟计（大库实测数十分钟），远超任何租约时长；持有者的声明
         * 若在整个解析段无人续期，钩子的"有主才不派生"判定会看到租约
         * 已过期而派生新写者反偷（真库实测的判决性失败）。本方法与
         * heartbeat_in_tx 走同一条 CLAIM_HEARTBEAT 语句、同一"零行=被偷"
         * 判定，差别只在事务归属：这里自带 BEGIN IMMEDIATE..COMMIT，由
         * 持有者进程的伴随心跳线程在**独立连接**上周期调用，绝不与主
         * 线程的连接共享任何状态。
         *
         * @return false（匹配零行）= 声明已被窃（自己的租约中途过期），
         *         调用方按 ClaimStolenError 语义优雅让位——窃取者拥有
         *         队列。
         *
         * @internal BUSY（撞上并发短写事务）按异常上抛，由调用方吞掉并
         * 在下一周期重试：BUSY 只说明锁被别人短暂持有，绝不等于被偷。
         */
        auto renew_update_lease(std::string_view holder, std::int64_t lease_ms)
            -> bool;

        /**
         * @brief 当前声明行，供诊断/测试：（holder, lease_until），对照
         *        调用方自己的时钟。无声明时为 nullopt。
         *
         * @internal
         * 返回前完全消费：中途弃置的结果挂住语句，本连接下一次写以
         * busy 失败（claim_update 的探测遵守同一规则）。至多一行。
         * 全店的结果循环不变式见链头类 GraphStoreBase 的类说明。
         */
        [[nodiscard]]
        auto update_claim_holder()
            -> std::optional<std::pair<std::string, std::int64_t>>;

        /**
         * @brief 更新协调状态的只读快照：声明存活/租约/持有者 pid 与
         *        pending_updates 全部路径。
         *
         * @internal
         * 一个 DEFERRED 事务内读两件东西后立即提交，pid 探活在事务之外做：
         * 绝不写、不心跳、不抢声明。`live` 与 `claim_update` 同规则（租约
         * 未到期；持有者记号带 pid 且进程已死则判死）。这是钩子快速标脏
         * 能"先问一句、再决定是否派生 update"的唯一依据。
         */
        [[nodiscard]]
        auto claim_snapshot() -> cg::db::ClaimSnapshot;

        /**
         * @brief 写一条协调事件审计行（coord_events，独立短事务）。
         *
         * 供埋点在事务之外补记（回滚后的 rollback、钩子的 enqueue-reject
         * 等）。失败（表缺席于补建窗口、busy 耗尽）静默返回 false——
         * 审计是旁路尽力而为通道，绝不把调用方的协调动作拖失败。
         */
        bool log_coord_event(const cg::db::CoordEventInput& input);

        /**
         * @brief 自 since_ms（unix 纪元毫秒）以来的协调事件，按 ts 升序。
         *
         * 失败/表缺席返回空（读侧与写侧同一容错哲学）。
         */
        [[nodiscard]]
        auto coord_events_since(std::int64_t since_ms)
            -> std::vector<cg::db::CoordEventRow>;

        /**
         * @brief 自 since_ms 以来各事件类型的条数（event 升序）。
         *
         * 供 `ccg hook status --json` 的 24 小时计数——一眼看出"昨晚发生
         * 过几次 steal/rollback"。
         */
        [[nodiscard]]
        auto coord_event_counts_since(std::int64_t since_ms)
            -> std::vector<std::pair<std::string, std::int64_t>>;

        /**
         * @brief 老化：删除早于 keep 窗口的行，并把总量压到 cap_rows 内。
         *
         * @param keep_ms 保留窗口（毫秒；截止 = now - keep_ms）。
         * @param cap_rows 行数封顶（按 ts 新者保留）。
         * @return 删除的行数；失败静默返回 0。
         */
        auto coord_events_age(std::int64_t keep_ms, std::int64_t cap_rows)
            -> std::size_t;

    private:
        /**
         * @internal 在**调用方已打开的事务内**插一条 coord_events
         * （steal/orphan-recover 与偷取写同事务提交：偷取成功=审计在，
         * 偷取回滚=什么都没发生）。任何失败吞掉返回 false——审计绝不
         * 反噬偷取/接管本体。
         */
        bool log_coord_event_tx_(const cg::db::CoordEventInput& input);

        /**
         * @internal 给一个已死 pid 的全部悬挂 run-start（之后没有同 pid
         * run-finish 的 run-start）补记 run-finish（reason=abandoned），
         * 与接管同一事务。被杀/断电的运行者自己写不了收尾——发现者
         * （接管者）代为闭合，运行黑洞从此有库内证据。补记的 finish
         * 让悬挂判定自愈为假，同一悬挂不会被下一个接管者重复补记。
         */
        void abandon_dangling_runs_tx_(
            std::int64_t     dead_pid,
            std::string_view discoverer);
    };

    void GraphStoreLease::enqueue_pending(std::span<const std::string> paths)
    {
        if (paths.empty())
        {
            return;
        }
        auto& ins = std::get<PENDING_INSERT>(*impl_->st_);
        Tx    t{*this, true};
        for (const std::string& path : paths)
        {
            ins.parameters.path = path;
            impl_->run(ins);
        }
        t.commit();
    }

    auto GraphStoreLease::claim_update(
        std::int64_t     lease_ms,
        std::string_view holder) -> bool
    {
        Tx t{*this, true};
        // 声明行存绝对 unix 纪元毫秒（租约协议的存活判据）：读它的另一个进程
        // 无需机器自身之外的共享时钟即可判定存活。
        const std::int64_t now = cg::util::cstd::epoch_ms();
        bool               live = false;
        // 接管审计的上下文（live=false 且确有旧行时随接管同事务落表）。
        const char*  recover_reason = nullptr;
        std::string  prev_holder;
        std::int64_t prev_pid = 0;
        std::int64_t prev_lease = 0;
        {
            auto& sel = std::get<CLAIM_BY_ID>(*impl_->st_);
            sel.parameters.id = 1;
            auto rows = impl_->run(sel);
            for (const auto& row : rows)
            {
                live = row.leaseUntil > now; // 过期 => 可窃取
                prev_holder = std::string{row.holder};
                prev_lease = static_cast<std::int64_t>(row.leaseUntil);
                if (!live)
                {
                    recover_reason = "lease-expired";
                }
                if (live)
                {
                    // 孤儿租约：持有进程已被宿主超时杀死（PostToolUse hook
                    // 超时即典型现场），lease_until 却仍是未来时间戳。只按
                    // 时间戳判定会让后续每个事件都入队后退出，队列停摆到
                    // 租约自然到期。持有者记号内嵌 pid 时立即探活；无 pid
                    // 的记号（测试/手写）退回纯租约语义。
                    const std::string  holder_text{row.holder};
                    const std::int64_t pid = holder_pid(holder_text);
                    if (pid > 0 && !cg::util::platform::process_alive(pid))
                    {
                        live = false;
                        prev_pid = pid;
                        recover_reason = "pid-dead";
                    }
                }
            }
        }
        if (live)
        {
            t.commit();
            return false;
        }
        const tab::UpdateClaim uc{};
        const std::int64_t     until = now + lease_ms;
        impl_->run(
            sqlpp::sqlite3::insert_into(uc)
                .set(
                    uc.id = std::int64_t{1},
                    uc.holder = holder,
                    uc.leaseUntil = until)
                .on_conflict(uc.id)
                .do_update(uc.holder = holder, uc.leaseUntil = until));
        if (recover_reason != nullptr && !prev_holder.empty())
        {
            // 与接管同一事务提交（见 log_coord_event_tx_ 的纪律注释）：
            // 被杀检测与孤儿接管是同一事件（orphan-recover），reason
            // 区分 pid-dead 与 lease-expired。
            (void)log_coord_event_tx_(
                CoordEventInput{
                    .event = CoordEvent::OrphanRecover,
                    .actor_holder = holder,
                    .other_holder = prev_holder,
                    .actor_pid = holder_pid(holder),
                    .other_pid = prev_pid,
                    .reason = recover_reason,
                    .detail = std::format(
                        "{{\"prevLeaseUntil\":{},\"prevHolderPid\":{}}}",
                        prev_lease,
                        prev_pid),
                });
            if (prev_pid > 0)
            {
                // 只有确证进程已死才补记（租约自然过期的持有者可能
                // 还活着，它的收尾仍会自己来）。
                abandon_dangling_runs_tx_(prev_pid, holder);
            }
        }
        t.commit();
        return true;
    }

    auto GraphStoreLease::steal_update(
        std::int64_t     lease_ms,
        std::string_view holder,
        std::string_view audit_detail)
        -> std::optional<std::pair<std::string, std::int64_t>>
    {
        Tx                                                  t{*this, true};
        std::optional<std::pair<std::string, std::int64_t>> displaced;
        {
            auto& sel = std::get<CLAIM_BY_ID>(*impl_->st_);
            sel.parameters.id = 1;
            auto rows = impl_->run(sel);
            for (const auto& row : rows)
            {
                displaced = std::pair{
                    std::string{row.holder},
                    static_cast<std::int64_t>(row.leaseUntil)};
            }
        }
        const tab::UpdateClaim uc{};
        const std::int64_t     until = cg::util::cstd::epoch_ms() + lease_ms;
        impl_->run(
            sqlpp::sqlite3::insert_into(uc)
                .set(
                    uc.id = std::int64_t{1},
                    uc.holder = holder,
                    uc.leaseUntil = until)
                .on_conflict(uc.id)
                .do_update(uc.holder = holder, uc.leaseUntil = until));
        // 只在顶替了仍活的声明时记 steal（过期/空行的接管是普通自愈，
        // 由 claim_update 的 orphan-recover/expire 审计覆盖，与调用方
        // "只在顶替活声明时出注记"的口径一致）；与偷取同一事务提交。
        if (displaced.has_value() && !displaced->first.empty()
            && displaced->second > cg::util::cstd::epoch_ms())
        {
            (void)log_coord_event_tx_(
                CoordEventInput{
                    .event = CoordEvent::Steal,
                    .actor_holder = holder,
                    .other_holder = displaced->first,
                    .actor_pid = holder_pid(holder),
                    .other_pid = holder_pid(displaced->first),
                    .reason = "index-takeover",
                    .detail = audit_detail.empty()
                                  ? std::format(
                                        R"({{"takeoverLeaseMs":{}}})",
                                        lease_ms)
                                  : std::string{audit_detail},
                });
        }
        t.commit();
        return displaced;
    }

    auto GraphStoreLease::peek_pending(
        std::int64_t     lease_ms,
        std::string_view holder) -> PendingPeek
    {
        PendingPeek out;
        Tx          t{*this, true};
        {
            auto& beat = std::get<CLAIM_HEARTBEAT>(*impl_->st_);
            beat.parameters.id = 1;
            beat.parameters.holder = to_string_param(holder);
            beat.parameters.leaseUntil = cg::util::cstd::epoch_ms() + lease_ms;
            if (impl_->run(beat).affected_rows == 0)
            {
                out.claim_lost = true;
                t.commit();
                return out;
            }
        }
        {
            auto& sel = std::get<PENDING_SELECT>(*impl_->st_);
            auto  rows = impl_->run(sel);
            for (const auto& row : rows)
            {
                out.files.emplace_back(row.path);
            }
        }
        // 刻意不删：批次结束后的 clear_covered 才是唯一的出队点。
        t.commit();
        return out;
    }

    template <typename Hash>
    auto GraphStoreLease::clear_covered(
        std::span<const PendingClearInput> entries,
        Hash&&                             current_hash,
        std::string_view                   holder,
        std::int64_t                       lease_ms) -> std::size_t
    {
        if (entries.empty())
        {
            return 0;
        }
        auto& del = std::get<PENDING_DELETE>(*impl_->st_);
        auto& ins = std::get<PENDING_INSERT>(*impl_->st_);
        Tx    t{*this, true};
        if (!holder.empty())
        {
            // 同一租约的守护：入队判定与删除必须发生在持有者仍拥有声明
            // 的期间。心跳匹配零行 = 运行中租约过期已被窃，新持有者拥有
            // 队列，本次出队整体放弃（行保留，下一批重新处理，安全）。
            auto& beat = std::get<CLAIM_HEARTBEAT>(*impl_->st_);
            beat.parameters.id = 1;
            beat.parameters.holder = to_string_param(holder);
            beat.parameters.leaseUntil = cg::util::cstd::epoch_ms() + lease_ms;
            if (impl_->run(beat).affected_rows == 0)
            {
                t.commit();
                return 0;
            }
        }
        // 库内记录的内容哈希：编辑 → 回退到原字节时，快照哈希与当前
        // 磁盘哈希会重新相等（决定哈希看不出编辑发生过），但引擎可能
        // 已经把中间状态写进了 files.content_hash。两者不一致说明索引
        // 不是当前字节的结论——保留队列行，让下一批重析。
        std::size_t removed = 0;
        for (const PendingClearInput& entry : entries)
        {
            if (!entry.tracked)
            {
                del.parameters.path = entry.path;
                removed +=
                    static_cast<std::size_t>(impl_->run(del).affected_rows);
                continue;
            }
            if (!entry.covered)
            {
                continue; // 本批没处理它：保留脏标记
            }
            // 判定哈希在 IMMEDIATE 事务内重算：调用方事务外算好的哈希与
            // DELETE 之间若发生编辑，旧实现会把编辑者的并发入队一并删掉。
            const std::string decided = current_hash(entry.path);
            if (decided != entry.snapshot_hash)
            {
                continue; // 批运行期间又变了：保留给下一批
            }
            // 批内 edit→revert 的残余窗口：字节已回到原样，但库里的
            // content_hash 记录的是中间状态。此时删除队列行就会永久留下
            // 一个与磁盘不符的索引，故索引哈希必须等于决定哈希。
            // 缺失（文件在批内被删除并 purge、或从未成功哈希）不构成
            // 反证：保守到永远保留会让持有者循环永不收敛（peek 非空→
            // 重跑→再保留），因此只在"有记录且不一致"时保留。
            const std::optional<std::string> indexed =
                indexed_hash_of_(entry.path);
            if (indexed.has_value() && *indexed != decided)
            {
                continue;
            }
            del.parameters.path = entry.path;
            const auto affected = impl_->run(del).affected_rows;
            if (affected == 0)
            {
                continue; // 行已不在队列（并发出队）：无事可做
            }
            removed += static_cast<std::size_t>(affected);
            // 删除后复核，封住最后一个窗口：哈希读取完成后、DELETE 执行
            // 前落地的编辑可能已经入队，却被同一条 DELETE 吃掉。此刻重读
            // 字节；与决策值不同就立即插回（DELETE 之后 INSERT 是全新行，
            // 不会被本事务已删的行挡住）。若编辑发生在本复核之后，它的
            // 入队必然晚于本次 DELETE，行自然存活。
            const std::string after = current_hash(entry.path);
            if (after != decided)
            {
                ins.parameters.path = entry.path;
                impl_->run(ins); // INSERT .. DO NOTHING
            }
        }
        t.commit();
        return removed;
    }

    auto GraphStoreLease::release_update(std::string_view holder) -> bool
    {
        auto& del = std::get<CLAIM_RELEASE>(*impl_->st_);
        del.parameters.id = 1;
        del.parameters.holder = to_string_param(holder);
        return impl_->run(del).affected_rows != 0;
    }

    auto GraphStoreLease::heartbeat_in_tx(
        std::string_view holder,
        std::int64_t     lease_ms) -> bool
    {
        auto& beat = std::get<CLAIM_HEARTBEAT>(*impl_->st_);
        beat.parameters.id = 1;
        beat.parameters.holder = to_string_param(holder);
        beat.parameters.leaseUntil = cg::util::cstd::epoch_ms() + lease_ms;
        return impl_->run(beat).affected_rows != 0;
    }

    auto GraphStoreLease::renew_update_lease(
        std::string_view holder,
        std::int64_t     lease_ms) -> bool
    {
        // 与 peek_pending 同款自足短事务形态：BEGIN IMMEDIATE 抢到锁的
        // 瞬间完成判定与续期，BUSY 按异常上抛交调用方处置（见块注释）。
        Tx         t{*this, true};
        const bool renewed = heartbeat_in_tx(holder, lease_ms);
        t.commit();
        return renewed;
    }

    auto GraphStoreLease::claim_snapshot() -> cg::db::ClaimSnapshot
    {
        ClaimSnapshot out;
        {
            // DEFERRED 读事务：批次可能正持有写锁，读在 WAL 下不受影响；
            // 结果循环全部跑完再提交，绝不中途弃置游标。
            Tx t{*this, false};
            {
                auto& sel = std::get<CLAIM_BY_ID>(*impl_->st_);
                sel.parameters.id = 1;
                auto rows = impl_->run(sel);
                for (const auto& row : rows)
                {
                    out.has_claim = true;
                    out.holder = std::string{row.holder};
                    out.lease_until = static_cast<std::int64_t>(row.leaseUntil);
                }
            }
            {
                auto& sel = std::get<PENDING_SELECT>(*impl_->st_);
                auto  rows = impl_->run(sel);
                for (const auto& row : rows)
                {
                    out.pending.emplace_back(row.path);
                }
            }
            t.commit();
        }
        // 探活在事务之外：OpenProcess 等系统调用不得跨事务持有读快照。
        if (out.has_claim && out.lease_until > cg::util::cstd::epoch_ms())
        {
            out.live = true;
            out.pid = holder_pid(out.holder);
            if (out.pid > 0 && !cg::util::platform::process_alive(out.pid))
            {
                out.live = false;
            }
        }
        return out;
    }

    bool GraphStoreLease::log_coord_event_tx_(
        const cg::db::CoordEventInput& input)
    {
        try
        {
            sqlite3_stmt* stmt = impl_->coord_stmt_(
                impl_->coord_ins_,
                "insert into coord_events"
                "(ts_ms,event,actor_holder,other_holder,actor_pid,other_pid,"
                "reason,detail) values(?,?,?,?,?,?,?,?)");
            if (stmt == nullptr)
            {
                return false;
            }
            // 空 string_view 的 data() 可为 nullptr——bind_coord_text 会把
            // 它绑成 NULL，撞上 NOT NULL 列（DEFAULT 只对缺省生效）；一律
            // 回退空串。
            const std::string event{name_of(input.event)};
            sqlite3_bind_int64(stmt, 1, cg::util::cstd::epoch_ms());
            bind_coord_text(stmt, 2, event);
            bind_coord_text(stmt, 3, input.actor_holder);
            bind_coord_text(stmt, 4, input.other_holder);
            sqlite3_bind_int64(stmt, 5, input.actor_pid);
            sqlite3_bind_int64(stmt, 6, input.other_pid);
            bind_coord_text(stmt, 7, input.reason);
            bind_coord_text(stmt, 8, input.detail);
            const int rc = sqlite3_step(stmt);
            return rc == SQLITE_DONE;
        }
        catch (const std::exception&)
        {
            return false;
        }
    }

    void GraphStoreLease::abandon_dangling_runs_tx_(
        std::int64_t     dead_pid,
        std::string_view discoverer)
    {
        try
        {
            sqlite3_stmt* stmt = impl_->coord_stmt_(
                impl_->coord_dangling_,
                "select actor_holder, ts_ms from coord_events s "
                "where s.event = 'run-start' and s.actor_pid = ? "
                "and not exists (select 1 from coord_events f "
                "where f.event = 'run-finish' and f.actor_pid = ? "
                "and f.ts_ms >= s.ts_ms)");
            if (stmt == nullptr)
            {
                return;
            }
            sqlite3_bind_int64(stmt, 1, dead_pid);
            sqlite3_bind_int64(stmt, 2, dead_pid);
            const std::int64_t now = cg::util::cstd::epoch_ms();
            int                rc = SQLITE_ROW;
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
            {
                const unsigned char* holder_text = sqlite3_column_text(stmt, 0);
                const std::int64_t   start_ts = sqlite3_column_int64(stmt, 1);
                const std::string    run_holder =
                    holder_text == nullptr
                        ? std::string{}
                        : std::string{
                              reinterpret_cast<const char*>(holder_text)};
                (void)log_coord_event_tx_(
                    CoordEventInput{
                        .event = CoordEvent::RunFinish,
                        .actor_holder = run_holder,
                        .other_holder = discoverer,
                        .actor_pid = dead_pid,
                        .other_pid = holder_pid(discoverer),
                        .reason = "abandoned",
                        .detail = std::format(
                            "{{\"abandonedAtMs\":{},\"startTsMs\":{}}}",
                            now,
                            start_ts),
                    });
            }
        }
        catch (const std::exception&)
        {
        }
    }

    bool GraphStoreLease::log_coord_event(const cg::db::CoordEventInput& input)
    {
        try
        {
            Tx         t{*this, true};
            const bool ok = log_coord_event_tx_(input);
            t.commit();
            return ok;
        }
        catch (const std::exception&)
        {
            return false;
        }
    }

    auto GraphStoreLease::coord_events_since(std::int64_t since_ms)
        -> std::vector<cg::db::CoordEventRow>
    {
        std::vector<CoordEventRow> out;
        try
        {
            sqlite3_stmt* stmt = impl_->coord_stmt_(
                impl_->coord_sel_,
                "select id,ts_ms,event,actor_holder,other_holder,actor_pid,"
                "other_pid,reason,detail from coord_events where ts_ms >= ? "
                "order by ts_ms,id");
            if (stmt == nullptr)
            {
                return out;
            }
            sqlite3_bind_int64(stmt, 1, since_ms);
            int rc = SQLITE_ROW;
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
            {
                CoordEventRow row;
                row.id = sqlite3_column_int64(stmt, 0);
                row.ts_ms = sqlite3_column_int64(stmt, 1);
                row.event = coord_column_text(stmt, 2);
                row.actor_holder = coord_column_text(stmt, 3);
                row.other_holder = coord_column_text(stmt, 4);
                row.actor_pid = sqlite3_column_int64(stmt, 5);
                row.other_pid = sqlite3_column_int64(stmt, 6);
                row.reason = coord_column_text(stmt, 7);
                row.detail = coord_column_text(stmt, 8);
                out.push_back(std::move(row));
            }
        }
        catch (const std::exception&)
        {
        }
        return out;
    }

    auto GraphStoreLease::coord_event_counts_since(std::int64_t since_ms)
        -> std::vector<std::pair<std::string, std::int64_t>>
    {
        std::vector<std::pair<std::string, std::int64_t>> out;
        try
        {
            sqlite3_stmt* stmt = impl_->coord_stmt_(
                impl_->coord_counts_,
                "select event,count(*) from coord_events where ts_ms >= ? "
                "group by event order by event");
            if (stmt == nullptr)
            {
                return out;
            }
            sqlite3_bind_int64(stmt, 1, since_ms);
            int rc = SQLITE_ROW;
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
            {
                const unsigned char* text = sqlite3_column_text(stmt, 0);
                out.emplace_back(
                    text == nullptr
                        ? std::string{}
                        : std::string{reinterpret_cast<const char*>(text)},
                    sqlite3_column_int64(stmt, 1));
            }
        }
        catch (const std::exception&)
        {
        }
        return out;
    }

    auto GraphStoreLease::coord_events_age(
        std::int64_t keep_ms,
        std::int64_t cap_rows) -> std::size_t
    {
        std::size_t removed = 0;
        try
        {
            Tx            t{*this, true};
            sqlite3_stmt* age = impl_->coord_stmt_(
                impl_->coord_age_,
                "delete from coord_events where ts_ms < ?");
            if (age != nullptr)
            {
                sqlite3_bind_int64(
                    age,
                    1,
                    cg::util::cstd::epoch_ms() - keep_ms);
                if (sqlite3_step(age) == SQLITE_DONE)
                {
                    removed += static_cast<std::size_t>(
                        sqlite3_changes(impl_->db_.native_handle()));
                }
            }
            // 行数封顶：总量超 cap 时按 ts 新者保留。COUNT 走主键索引，
            // 空表/小表上是微秒级——老化入口可以挂在每次 flush 上。
            sqlite3_stmt* trim = impl_->coord_stmt_(
                impl_->coord_trim_,
                "delete from coord_events where id not in "
                "(select id from coord_events order by ts_ms desc, id desc "
                "limit ?)");
            std::int64_t total = 0;
            {
                sqlite3_stmt* cnt = impl_->coord_stmt_(
                    impl_->coord_cnt_,
                    "select count(*) from coord_events");
                if (cnt != nullptr && sqlite3_step(cnt) == SQLITE_ROW)
                {
                    total = sqlite3_column_int64(cnt, 0);
                }
            }
            if (trim != nullptr && total > cap_rows)
            {
                sqlite3_bind_int64(trim, 1, cap_rows);
                if (sqlite3_step(trim) == SQLITE_DONE)
                {
                    removed += static_cast<std::size_t>(
                        sqlite3_changes(impl_->db_.native_handle()));
                }
            }
            t.commit();
        }
        catch (const std::exception&)
        {
        }
        return removed;
    }

    auto GraphStoreLease::update_claim_holder()
        -> std::optional<std::pair<std::string, std::int64_t>>
    {
        std::optional<std::pair<std::string, std::int64_t>> out;
        auto& sel = std::get<CLAIM_BY_ID>(*impl_->st_);
        sel.parameters.id = 1;
        auto rows = impl_->run(sel);
        for (const auto& row : rows)
        {
            out = std::pair{
                std::string{row.holder},
                static_cast<std::int64_t>(row.leaseUntil)};
        }
        return out;
    }

} // namespace cg::db::store_detail
