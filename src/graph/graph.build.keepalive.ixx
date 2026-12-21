/**
 * @module cg.graph.build.keepalive
 *
 * @brief 租约心跳：解析期的伴随心跳线程，与提交期事务内的节流心跳拍。
 *
 * @internal cg.graph.build 再导出本单元，细节命名空间的
 *           名字对导入方照旧可见。
 */
export module cg.graph.build.keepalive;

import std;
import cg.db.schema;
import cg.db.store;
import cg.graph.build.model;

export namespace cg::graph
{
    namespace detail
    {
        /**
         * @brief 解析段租约心跳（真库实测事故的修复）：伴随线程在独立连接
         *        上周期续租，把"声明仍归本进程"的事实持续证明到解析段结束。
         *
         * 病根：解析段只读、不持锁、耗时以分钟到数十分钟计（大库实测 26 分
         * 钟），而全部既有续约点——提交段事务内心跳、批间 peek、批后出队
         * ——都发生在解析完成**之后**；租约（百秒级）在解析中途过期后，钩
         * 子按"过期可偷"语义派生新写者反偷，索引在提交段第一个心跳点才发
         * 现易主而整场弃权。本类在解析段开始时起一条伴随 jthread，用它
         * **自己独占**的 GraphStore 连接周期执行 renew_update_lease（与
         * peek_pending 同款短 IMMEDIATE 事务形态；绝不触碰主线程的连接与
         * 语句缓存，跨线程共享那些可变状态即数据竞争）；提交段拿写锁之前
         * 由主线程 stop()，续租职责交还事务内的 heartbeat_in_tx。
         *
         * 失败语义：心跳匹配零行 = 租约真被偷，置 stolen 标志后线程自行收
         * 摊；主线程在 stop() 后检查并按 ClaimStolenError 语义优雅让位（干
         * 净退出、队列归窃者）。BUSY/IO 异常吞掉、下一周期重试——BUSY 只说
         * 明锁被别人短暂持有，绝不等于被偷。连接打不开（盘错误等）时线程
         * 静默退出：剩余租约仍由既有心跳点兜底，行为退回修复之前，绝不更
         * 糟。周期等待可被 stop() 即刻唤醒（condition_variable），join 恒快。
         *
         * 首拍时序：每个周期先等待后续租（不在本线程启动瞬间落库）——第
         * 一拍若即刻写库，会在主连接解析段的读快照窗口上推进 WAL，把提
         * 交段的 BEGIN 升级送进忙处理器救不回的快照冲突形态。解析段开头
         * 至多一个周期的无续租由自适应初始租约覆盖。
         */
        class ParseLeaseKeepalive
        {
        public:
            ParseLeaseKeepalive(
                std::string  db_path,
                std::string  holder,
                std::int64_t lease_ms,
                std::int64_t period_ms);
            ~ParseLeaseKeepalive();
            ParseLeaseKeepalive(const ParseLeaseKeepalive&) = delete;
            ParseLeaseKeepalive& operator=(const ParseLeaseKeepalive&) = delete;
            ParseLeaseKeepalive(ParseLeaseKeepalive&&) = delete;
            ParseLeaseKeepalive& operator=(ParseLeaseKeepalive&&) = delete;

            /** @brief 请求停止并 join（幂等；提交段拿写锁前调用）。 */
            void stop();

            /** @brief 心跳已发现租约被偷（stop 之后读取才有定论）。 */
            [[nodiscard]]
            bool stolen() const
            {
                return stolen_.load();
            }

            /** @brief 成功续租次数（观测面：证明解析期确实有人在续租）。 */
            [[nodiscard]]
            std::int64_t beats() const
            {
                return beats_.load();
            }

        private:
            void note_stop_();
            void loop_();

            std::string  db_path_;
            std::string  holder_;
            std::int64_t lease_ms_;
            std::int64_t period_ms_;
            // 声明序=析构逆序的依赖：thread_（join）必须先于它捕获 this 的
            // 同步原语（cv_/mx_）消亡；store_ 挂在线程函数栈上，join 后自然
            // 已随线程退出而关闭。
            std::jthread              thread_;
            std::mutex                mx_;
            std::condition_variable   cv_;
            bool                      stopping_ = false; // 仅在 mx_ 下读写
            std::atomic<bool>         stolen_{false};
            std::atomic<std::int64_t> beats_{0};
        };

        ParseLeaseKeepalive::ParseLeaseKeepalive(
            std::string  db_path,
            std::string  holder,
            std::int64_t lease_ms,
            std::int64_t period_ms)
            : db_path_(std::move(db_path)), holder_(std::move(holder)),
              lease_ms_(lease_ms), period_ms_(period_ms),
              thread_{[this] { loop_(); }}
        {
        }

        ParseLeaseKeepalive::~ParseLeaseKeepalive() { stop(); }

        void ParseLeaseKeepalive::note_stop_()
        {
            {
                const std::lock_guard lock{mx_};
                stopping_ = true;
            }
            cv_.notify_all();
        }

        void ParseLeaseKeepalive::stop()
        {
            note_stop_();
            if (thread_.joinable())
            {
                thread_.join();
            }
        }

        void ParseLeaseKeepalive::loop_()
        {
            // 独占连接：与主线程的 GraphStore 之间零共享（连接句柄、语句缓
            // 存、interner 全是每实例私有）。短 busy——撞锁快速回到周期等
            // 待，绝不钉在锁队列上。
            std::optional<cg::db::GraphStore> store;
            try
            {
                store.emplace(
                    db_path_,
                    cg::db::default_lease_keepalive_busy_ms);
            }
            catch (const std::exception&)
            {
                return; // 打不开就退回修复前行为，既有心跳点兜底
            }
            for (;;)
            {
                // 先等后租：线程启动瞬间就落第一拍会在主连接尚持读快照的
                // 窗口上推进 WAL，把两者送进快照冲突的互撞（接管收尾的追
                // 轮提交段实测被这一拍钉死成无限自旋）。首个周期（至多
                // lease/4、上限 60s）不续租，由自适应初始租约（远大于一个
                // 周期）完全覆盖，语义无损。
                std::unique_lock lock{mx_};
                cv_.wait_for(
                    lock,
                    std::chrono::milliseconds{period_ms_},
                    [this] { return stopping_; });
                if (stopping_)
                {
                    return;
                }
                try
                {
                    if (!store->renew_update_lease(holder_, lease_ms_))
                    {
                        stolen_.store(true);
                        return; // 租约真被偷：收摊，让主线程优雅让位
                    }
                    ++beats_;
                }
                catch (const std::exception&)
                {
                    // BUSY/IO：容忍，下一周期再试（BUSY 绝不等于被偷）。
                }
            }
        }

        /**
         * @brief 事务内心跳状态（跨段共享的节流视图）。
         *
         * @internal 按墙钟节流（默认 60s），零行 = 租约已被偷，抛出经
         *           ~Tx 干净 ROLLBACK——把"双写者"降级为"干净失败重跑"，
         *           绝不改写窃取者的行（UPDATE 带 WHERE holder=?）。续期
         *           走 db 层的 heartbeat_in_tx 单点（SQLite 无嵌套事务、
         *           peek_pending 的短事务模式在写事务内不可用，同事务再
         *           执行一条已预编译的 CLAIM_HEARTBEAT 是唯一合法接缝）。
         */
        struct LeaseBeat
        {
            std::string  holder;
            std::int64_t lease_ms = 0;
            std::int64_t interval_ms = 60'000;
            std::optional<std::chrono::steady_clock::time_point> next = std::nullopt;
        };

        /** @brief 事务内租约心跳拍（节流与被偷让位语义见 LeaseBeat）。 */
        inline void lease_beat(cg::db::GraphStore& store, LeaseBeat& beat)
        {
            if (beat.holder.empty())
            {
                return; // 非协调：一次字符串判空的代价
            }
            const auto beat_now = std::chrono::steady_clock::now();
            if (beat.next.has_value() && beat_now < *beat.next)
            {
                return;
            }
            beat.next = beat_now + std::chrono::milliseconds{beat.interval_ms};
            if (!store.heartbeat_in_tx(beat.holder, beat.lease_ms))
            {
                // 专设异常类型：增量持有者（caller_holder 的 update）捕获
                // 它优雅让位（队列保留、退出 0），索引路径则按普通失败上
                // 抛。消息保持既有文本（e2e 断言锚）。
                throw ClaimStolenError(
                    "ccg index: claim stolen mid-commit (lease "
                    "expired) - nothing written; the thief owns the "
                    "queue; re-run when idle");
            }
        }
    } // namespace detail
} // namespace cg::graph
