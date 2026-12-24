/**
 * @module cg.graph.incrcapture
 *
 * @brief 被删行下游的旧边见证捕获域（值语义域对象）。
 *
 * @internal cg.graph.build 以值成员嵌入并再导出本单元。
 */

export module cg.graph.incrcapture;

import std;
import cg.db.schema;
import cg.db.store;

export namespace cg::graph
{
    namespace detail
    {

        /**
         * @brief 槽的稳定编号写成一行：属主编号、0x1f、变量名编号，两个
         *        十进制数。
         *
         * @internal 延迟批把被删槽的见证落进 meta（dispatch_prev_slots）
         *           给收敛批；这是批间传递的临时清单，不是事实来源，
         *           直接记编号，不为了它反查文本。
         */
        [[nodiscard]]
        inline auto slot_id_line(cg::db::SlotId id) -> std::string
        {
            return std::format("{}\x1f{}", id.owner, id.var);
        }

        /**
         * @brief 从一行文本读回槽的稳定编号；不是两个正整数加 0x1f 分隔
         *        的形态时无值（调用方丢弃该行）。
         */
        [[nodiscard]]
        inline auto parse_slot_id_line(std::string_view line)
            -> std::optional<cg::db::SlotId>
        {
            const char*    first = line.data();
            const char*    last = first + line.size();
            cg::db::SlotId id;
            const auto [owner_end, owner_ec] =
                std::from_chars(first, last, id.owner);
            if (owner_ec != std::errc{} || owner_end == last
                || *owner_end != '\x1f' || id.owner <= 0)
            {
                return std::nullopt;
            }
            const auto [var_end, var_ec] =
                std::from_chars(owner_end + 1, last, id.var);
            if (var_ec != std::errc{} || var_end != last || id.var <= 0)
            {
                return std::nullopt;
            }
            return id;
        }

        /**
         * @brief 增量捕获：本批被 purge/erase 文件的旧边见证（评审
         *        红线"被删行下游"）。
         *
         * @internal store 阶段逐文件累积；非延迟批直接交给 dispatch_commit，
         *           延迟批落 meta（dispatch_prev_*）给收敛批。服务依赖
         *           （store 与 dispatch 启用判定）经参数传入，域对象不
         *           持有服务引用。
         */
        struct IncrCapture
        {
            IncrCapture() = default;
            IncrCapture(const IncrCapture&) = delete;
            IncrCapture& operator=(const IncrCapture&) = delete;
            IncrCapture(IncrCapture&&) = delete;
            IncrCapture& operator=(IncrCapture&&) = delete;

            std::vector<cg::db::SlotId> incr_prev_slots_;
            std::vector<std::string>    incr_prev_callees_;
            std::vector<std::string>    incr_doomed_keys_;
            std::vector<std::string>    incr_doomed_names_;

            /** @brief purge/erase 前捕获该文件的派生数据旧边见证（只读不删）。
             */
            void capture_analysis_purge_(
                cg::db::GraphStore&            store,
                bool                           dispatch_enabled,
                cg::db::FileId                 fid,
                std::span<const cg::db::StrId> fresh)
            {
                if (!dispatch_enabled)
                {
                    return;
                }
                const cg::db::PurgeCapture cap =
                    store.capture_analysis_purge(fid, fresh);
                incr_prev_slots_.insert(
                    incr_prev_slots_.end(),
                    cap.slots.begin(),
                    cap.slots.end());
                incr_prev_callees_.insert(
                    incr_prev_callees_.end(),
                    cap.callee_keys.begin(),
                    cap.callee_keys.end());
                incr_doomed_keys_.insert(
                    incr_doomed_keys_.end(),
                    cap.doomed_keys.begin(),
                    cap.doomed_keys.end());
                incr_doomed_names_.insert(
                    incr_doomed_names_.end(),
                    cap.doomed_names.begin(),
                    cap.doomed_names.end());
            }
        };
    } // namespace detail
} // namespace cg::graph
