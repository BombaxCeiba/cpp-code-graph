/**
 * @module cg.clang.pch.plan.rewrite
 *
 * @brief 影子规划的改写段（PchRewrite）：把本批命令里的消费者改写为消费
 * 影子或文本回退，cl 方言的生产者剥掉 /Yc 后留在解析集里。
 */
export module cg.clang.pch.plan.rewrite;

import std;
import cg.util;
import cg.clang.compile_db;
import cg.clang.pch.paths;
import cg.clang.pch.inject;
import cg.clang.pch.plan.discovery;
import cg.clang.pch.plan.shadows;

export namespace cg::clang
{

    namespace detail
    {

        /**
         * @brief 影子规划的改写段：消费者改写与生产者剥离。
         *
         * @internal 构造即接收本批命令并跑完改写：命令先按原样持有，改写
         * 结果写进 rewritten（GNU 生产者是从解析集剔除的，不进其中）。
         * 去向计数与逐 TU 备注是本类的值成员，由调用方并入结果对象。
         */
        class PchRewrite
        {
        public:
            PchRewrite(
                std::vector<CompileCommand>           commands_in,
                const PchDiscovery&                   discovery,
                const cg::util::StringMap<ShadowUse>& shadows);

            /// 本批命令（构造时移入；改写时逐条取走）。
            std::vector<CompileCommand> commands;
            /// 改写后的命令。
            std::vector<CompileCommand> rewritten;
            /// 被剔除的 GNU 生产者数。
            std::size_t producers_skipped = 0;
            /// 文本回退的消费者数（不含降级重放）。
            std::size_t text_fallback = 0;
            /// 消费记录 PCH 的降级重放数。
            std::size_t replay_degraded = 0;
            /// 消费者数。
            std::size_t consumers = 0;
            /// 改写段产生的逐 TU 备注。
            std::vector<std::string> tu_notes;
        };

        PchRewrite::PchRewrite(
            std::vector<CompileCommand>           commands_in,
            const PchDiscovery&                   discovery,
            const cg::util::StringMap<ShadowUse>& shadows)
        {
            commands = std::move(commands_in);
            rewritten.reserve(commands.size());
            for (CompileCommand& c : commands)
            {
                if (c.pch_create)
                {
                    if (!detail::is_cl_command(c))
                    {
                        ++producers_skipped;
                        continue;
                    }
                    c.argv = detail::strip_yc(c.argv);
                    c.pch.status = PchUse::Status::none;
                    c.pch.identity.clear();
                    rewritten.push_back(std::move(c));
                    continue;
                }
                // 消费者身份经唯一判定点合并（cdb 令牌识别 vs 旁车记录），
                // 不再就地拼。判定结果整组写回：cdb 已判定的条目函数原样
                // 返回其识别面（等价于原代码的跳过不写），旁车命中的条目
                // 取得 pch_key/pch_header 并补 pch_involved——与原合并语义
                // 逐条一致。
                const cg::clang::detail::SidecarPchFacts* facts = nullptr;
                if (const auto it =
                        discovery.sidecar_by_file.find(fold(c.file));
                    it != discovery.sidecar_by_file.end())
                {
                    facts = &it->second;
                }
                const cg::clang::detail::PchConsumerVerdict verdict =
                    cg::clang::detail::resolve_pch_consumer(c, facts);
                c.pch_use = verdict.use;
                c.pch_path = verdict.path;
                c.pch_header = verdict.header;
                c.pch_involved = c.pch_involved || verdict.sidecar_sourced;
                if (!c.pch_use)
                {
                    if (c.pch_involved)
                    {
                        // 隐式 PCH（`-include` 头旁有 .pch/.gch）：loader 已把
                        // -include 改写为转发形式绕开自动加载；没有记录的
                        // producer → 文本回退。
                        c.pch.status = PchUse::Status::text_fallback;
                        c.pch.identity = "text";
                        c.pch.note =
                            "pch-producer-missing: implicit PCH beside a "
                            "-include header - text fallback "
                            "(the -include flag was rewritten to bypass the "
                            "implicit load)";
                        ++text_fallback;
                        tu_notes.push_back(
                            std::format(
                                "{}: {}",
                                cg::util::norm_path(c.file),
                                c.pch.note));
                    }
                    rewritten.push_back(std::move(c));
                    continue;
                }
                ++consumers;
                const std::string key = fold(c.pch_path);
                const auto        sit = shadows.find(key);
                const bool linked = discovery.producers.contains(key)
                                    && sit != shadows.end() && sit->second.ok;
                if (linked)
                {
                    c.argv = detail::inject_shadow(c.argv, sit->second.path);
                    c.pch_fallback_argv = detail::strip_include_pch(c.argv);
                    c.pch.status = PchUse::Status::shadow;
                    c.pch.identity = sit->second.identity;
                    c.pch.shadow_path = sit->second.path;
                    c.pch.note.clear();
                    rewritten.push_back(std::move(c));
                    continue;
                }
                const auto pit = discovery.producers.find(key);
                if (pit == discovery.producers.end())
                {
                    // 没有记录的生产命令：禁止合成 recipe，直接文本回退。
                    if (discovery.replay_degraded && !c.pch_path.empty()
                        && detail::is_file(c.pch_path))
                    {
                        c.argv = detail::inject_shadow(
                            std::move(c.argv),
                            c.pch_path);
                        c.pch.status = PchUse::Status::replay_degraded;
                        c.pch.identity = "replay-degraded";
                        c.pch.note = "replay-degraded (graph incomplete: no "
                                     "DetailedPreprocessingRecord)";
                        ++replay_degraded;
                        tu_notes.push_back(
                            std::format(
                                "{}: {}",
                                cg::util::norm_path(c.file),
                                c.pch.note));
                        rewritten.push_back(std::move(c));
                        continue;
                    }
                    c.argv = detail::strip_include_pch(std::move(c.argv));
                    c.pch_fallback_argv = c.argv;
                    c.pch.status = PchUse::Status::text_fallback;
                    c.pch.identity = "text";
                    const bool recorded_exists =
                        !c.pch_path.empty() && detail::is_file(c.pch_path);
                    c.pch.note =
                        recorded_exists
                            ? "pch-rejected: the recorded PCH was not "
                              "produced by this engine - never consumed "
                              "directly; text fallback"
                            : (c.pch_path.empty()
                                   ? "pch-producer-missing: no recorded "
                                     "producer command - text fallback "
                                     "(recipe synthesis is forbidden)"
                                   : "pch-missing: the recorded PCH (and a "
                                     "producer command) is absent - text "
                                     "fallback");
                    ++text_fallback;
                    tu_notes.push_back(
                        std::format(
                            "{}: {}",
                            cg::util::norm_path(c.file),
                            c.pch.note));
                    rewritten.push_back(std::move(c));
                    continue;
                }
                c.argv = detail::strip_include_pch(std::move(c.argv));
                c.pch_fallback_argv = c.argv;
                c.pch.status = PchUse::Status::text_fallback;
                c.pch.identity = "text";
                const std::string reason =
                    sit != shadows.end() && !sit->second.note.empty()
                        ? sit->second.note
                        : std::string{"pch-build-failed"};
                c.pch.note = std::format("{} - text fallback", reason);
                ++text_fallback;
                tu_notes.push_back(
                    std::format(
                        "{}: {}",
                        cg::util::norm_path(c.file),
                        c.pch.note));
                rewritten.push_back(std::move(c));
            }
        }

    } // namespace detail
} // namespace cg::clang
