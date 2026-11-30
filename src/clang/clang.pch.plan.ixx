

/**
 * @module cg.clang.pch.plan
 *
 * @brief 影子规划的总编排 plan_pch：门禁、发现、台账装载、影子规划、
 * 消费者改写、清单写回各段依次跑完，结果并入结果对象。
 *
 * @internal 各段是拥有数据的类，各占一个子单元：发现段定下门禁结论与
 * 生产者集合，台账段管缓存身份与清单，影子段逐个生产者判定复用、受赠或
 * 本地构建，改写段改写本批命令。各段产出的计数、备注与命令由本函数并入
 * 结果对象，并入次序与各段产生的次序一致。
 */
export module cg.clang.pch.plan;

import std;
import cg.clang.compile_db;
import cg.clang.pch.model;
import cg.clang.pch.plan.discovery;
import cg.clang.pch.plan.ledger;
import cg.clang.pch.plan.shadows;
import cg.clang.pch.plan.rewrite;

export namespace cg::clang
{

    /**
     * @brief 规划 PCH 消费：发现、构建/复用影子、改写消费者 argv。
     *
     * @param commands 本次要解析的条目（update 时可能是过滤后的子集）。
     * @param coverage 全量编译数据库条目（发现 producer 的权威集合）。
     * @param opt PCH 扫描选项（配置目录等输入，donor 定位的前提）。
     */
    [[nodiscard]]
    inline auto plan_pch(
        std::vector<CompileCommand>        commands,
        const std::vector<CompileCommand>& coverage,
        const PchOptions&                  opt) -> PchPlanResult
    {
        PchPlanResult out;
        out.commands = std::move(commands);

        detail::PchDiscovery discovery(out.commands, coverage, opt);
        if (discovery.disabled)
        {
            return out;
        }
        if (discovery.no_data)
        {
            return out;
        }
        discovery.collect(coverage, opt);

        detail::PchLedger ledger(opt);
        out.cache_dir = ledger.engine_dir;

        detail::PchShadows shadows;
        shadows.plan_all(discovery, ledger, opt);
        out.built = shadows.built;
        out.reused = shadows.reused;
        out.donated = shadows.donated;
        out.tu_notes = std::move(shadows.tu_notes);

        detail::PchRewrite rewrite(
            std::move(out.commands),
            discovery,
            shadows.shadows);
        out.commands = std::move(rewrite.rewritten);
        out.producers_skipped = rewrite.producers_skipped;
        out.text_fallback = rewrite.text_fallback;
        out.replay_degraded = rewrite.replay_degraded;
        out.consumers = rewrite.consumers;
        out.tu_notes.insert(
            out.tu_notes.end(),
            std::make_move_iterator(rewrite.tu_notes.begin()),
            std::make_move_iterator(rewrite.tu_notes.end()));

        ledger.sweep(opt);
        out.notes.insert(
            out.notes.end(),
            std::make_move_iterator(ledger.notes.begin()),
            std::make_move_iterator(ledger.notes.end()));

        out.notes.push_back(
            std::format(
                "shadow PCH: {} built, {} reused ({} donor), "
                "{} text fallbacks, "
                "{} unusable, {} replay-degraded, "
                "{} consumer TU(s), {} producer TU(s) skipped (cache {})",
                out.built,
                out.reused,
                out.donated,
                out.text_fallback,
                out.unusable,
                out.replay_degraded,
                out.consumers,
                out.producers_skipped,
                ledger.engine_dir.empty() ? std::string{"<none>"}
                                          : ledger.engine_dir));
        return out;
    }
} // namespace cg::clang
