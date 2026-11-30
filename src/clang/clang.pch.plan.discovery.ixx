/**
 * @module cg.clang.pch.plan.discovery
 *
 * @brief 影子规划的发现段（PchDiscovery）：门禁结论、旁车装载、发现集
 * 装载、生产者收集与被引用的生产者集合。
 */
export module cg.clang.pch.plan.discovery;

import std;
import cg.util;
import cg.util.cstd;
import cg.clang.compile_db;
import cg.clang.pch.model;
import cg.clang.pch.paths;
import cg.clang.pch.sidecar;
import cg.clang.pch.incdirs;

export namespace cg::clang
{

    namespace detail
    {

        /**
         * @brief 判据：一条编译命令记录带任何 PCH 数据（携带标记、生产或
         *        消费预编译头）。
         *
         * @internal 门禁结论里命令侧的信号：本次要解析的条目与全量编译
         *           数据库条目各查一遍，任一命中即算命令带 PCH 数据。
         */
        [[nodiscard]]
        inline auto command_has_pch_data(const CompileCommand& c) -> bool
        {
            return c.pch_involved || c.pch_create || c.pch_use;
        }

        /**
         * @brief 影子规划的发现段：门禁结论、旁车、发现集、生产者与引用面。
         *
         * @internal 构造即装载旁车并判下两条门禁结论（环境变量把影子通道
         * 整体关掉、命令与旁车都不带 PCH 数据）；门禁放行后由调用方调用
         * collect：装载发现集（本配置的条目里看不见消费者时重读全量编译
         * 数据库）、收集生产者（编译数据库记录之上叠加旁车记录）、按文件
         * 索引旁车消费者的识别面、定下被消费者引用的生产者集合。
         */
        class PchDiscovery
        {
        public:
            PchDiscovery(
                const std::vector<CompileCommand>& commands,
                const std::vector<CompileCommand>& coverage,
                const PchOptions&                  opt);

            /// 装载发现集并收集生产者、旁车消费者与引用面。
            void collect(
                const std::vector<CompileCommand>& coverage,
                const PchOptions&                  opt);

            /// 环境变量 CCG_PCH_MODE=off：影子通道整体关闭，规划到此为止。
            bool disabled = false;
            /// 命令与旁车都不带任何 PCH 数据（零变化门禁），规划到此为止。
            bool no_data = false;
            /// 旁车文件在盘上存在；内容无效或陈旧时 sidecar 仍为空。
            bool sidecar_file = false;
            /// MSBuild 旁车 pch.json 的内容；文件不存在、无效或陈旧时为空。
            std::optional<detail::Sidecar> sidecar;
            /// 显式选择消费记录 PCH 的降级重放（图不完整）。
            bool replay_degraded = false;
            /// 发现集：发现生产者只认的构建系统记录（条目命令）。
            std::vector<CompileCommand> discovery;
            /// 生产者记录，按折叠后的 PCH 输出路径索引。
            cg::util::StringMap<detail::ProducerRec> producers;
            /// 旁车记录的消费者（编译数据库剥离了 /Yc /Fp 时的消费者来源）。
            std::vector<detail::SidecarConsumer> sidecar_consumers;
            /// 旁车消费者的识别面（关联键与伞头），按折叠后的源文件索引。
            cg::util::StringMap<cg::clang::detail::SidecarPchFacts>
                sidecar_by_file;
            /// 被消费者引用的生产者键；未被引用的生产者不构建影子。
            cg::util::StringMap<bool> referenced;
        };

        PchDiscovery::PchDiscovery(
            const std::vector<CompileCommand>& commands,
            const std::vector<CompileCommand>& coverage,
            const PchOptions&                  opt)
        {
            sidecar_file =
                !opt.sidecar_path.empty() && detail::is_file(opt.sidecar_path);
            if (sidecar_file)
            {
                sidecar =
                    detail::load_sidecar(opt.sidecar_path, opt.compile_db_path);
            }
            const bool cmd_data =
                std::ranges::any_of(commands, command_has_pch_data)
                || std::ranges::any_of(coverage, command_has_pch_data);
            const bool sidecar_data =
                sidecar.has_value()
                && (!sidecar->producers.empty() || !sidecar->consumers.empty());
            const auto mode = cg::util::cstd::get_env("CCG_PCH_MODE");
            disabled = mode.has_value() && *mode == "off";
            // 无 PCH 数据：零变化门禁——绝不建 pch 目录/清单。无效或陈旧
            // 的 pch.json 在此被静默忽略：它不得让无 PCH 工程留下任何
            // PCH 痕迹（note、空 manifest、缓存目录都不能出现）。
            no_data = !cmd_data && !sidecar_data;
            replay_degraded =
                opt.replay_degraded
                || (mode.has_value() && *mode == "replay-degraded");
        }

        void PchDiscovery::collect(
            const std::vector<CompileCommand>& coverage,
            const PchOptions&                  opt)
        {
            // 全量 cdb 重新加载（仅当本配置的条目里能看见消费者而 producer
            // 可能因根过滤缺席时）。发现只认构建系统记录。
            discovery = coverage;
            const bool coverage_has_consumer = std::ranges::any_of(
                discovery,
                [](const CompileCommand& c) { return c.pch_use; });
            if (!coverage_has_consumer && !opt.compile_db_path.empty())
            {
                try
                {
                    discovery = cg::clang::load(opt.compile_db_path, {});
                }
                catch (const std::exception&)
                {
                    discovery = coverage;
                }
            }

            for (const CompileCommand& c : discovery)
            {
                if (!c.pch_create || c.pch_output.empty())
                {
                    continue;
                }
                detail::ProducerRec rec;
                rec.display_key = cg::util::norm_path(c.pch_output);
                rec.key = fold(c.pch_output);
                rec.input = c.file;
                rec.directory = c.directory;
                rec.umbrella = c.pch_header;
                rec.forced = c.forced_includes;
                rec.argv = c.argv;
                // loader 的结构化 forced_includes 不含 `-imacros`（它不是
                // 强制包含而是宏注入），这里再从记录的 argv 补一次种子；两者
                // 求并集，重复无害。
                for (const std::string& f :
                     detail::forced_includes_of(rec.argv, rec.directory))
                {
                    if (std::ranges::find(rec.forced, f) == rec.forced.end())
                    {
                        rec.forced.push_back(f);
                    }
                }
                // loader 已从 /Yc//Yu//Fp 或 --driver-mode=cl 推断方言；重放与
                // producer 跳过判定必须用同一信号（raw MSVC cdb 没有
                // --driver-mode=cl，只靠 argv[0]=cl.exe）。
                rec.cl_mode = detail::is_cl_command(c);
                rec.cxx = detail::producer_is_cxx(rec.argv, rec.input);
                detail::upsert_producer(producers, std::move(rec), false);
            }

            // MSBuild sidecar：producers 覆盖 cdb（cdb 保持剥离 /Yc /Fp）。
            if (sidecar_file)
            {
                if (sidecar.has_value())
                {
                    for (const detail::SidecarProducer& p : sidecar->producers)
                    {
                        detail::ProducerRec rec;
                        rec.display_key = p.pch_key;
                        rec.key = fold(p.pch_key);
                        rec.input = p.source;
                        rec.directory = p.cwd;
                        rec.umbrella = p.umbrella;
                        rec.argv.clear();
                        for (std::size_t i = 1; i < p.argv.size(); ++i)
                        {
                            if (i == 1 && p.argv[i] == "--driver-mode=cl")
                            {
                                continue; // 重放自行补模式旗标
                            }
                            rec.argv.push_back(p.argv[i]);
                        }
                        // 旁车 argv 是 /Yc 命令的逐字记录，没有过 cdb 载入的
                        // 宏值归一化；与消费者命令行共用同一函数后，影子 PCH
                        // 烙进的宏值才能与之按字节一致（装载期宏值比对任一侧
                        // 带原始空白即拒载、整组 TU 降级文本重放）。
                        cg::clang::detail::normalize_macro_values(rec.argv);
                        // `/FI` 与 umbrella 是彼此独立的 PCH 构建输入（自建
                        // 夹具实证）。逐字 argv 里的强制包含必须进入闭包，
                        // 否则改了被强制包含的头仍会复用陈旧影子。
                        rec.forced =
                            detail::forced_includes_of(rec.argv, p.cwd);
                        if (!p.umbrella_path.empty()
                            && std::ranges::find(rec.forced, p.umbrella_path)
                                   == rec.forced.end())
                        {
                            rec.forced.push_back(p.umbrella_path);
                        }
                        rec.cl_mode = true;
                        rec.cxx = detail::producer_is_cxx(rec.argv, rec.input);
                        rec.from_sidecar = true;
                        detail::upsert_producer(
                            producers,
                            std::move(rec),
                            true);
                    }
                    sidecar_consumers = sidecar->consumers;
                }
                // 无效/陈旧的 sidecar 静默忽略：cdb 自身的记录（若有）继续
                // 生效；没有 cdb 记录时就是纯文本解析，不留 PCH 痕迹。
            }
            // 旁车消费者按文件归属索引（同文件多记录后者胜）：只留识别面
            // （关联键与伞头），file 是数据源组织信息，留在 SidecarConsumer
            // 不进判定。
            for (const detail::SidecarConsumer& c : sidecar_consumers)
            {
                sidecar_by_file.insert_or_assign(
                    fold(c.file),
                    cg::clang::detail::SidecarPchFacts{
                        .pch_key = c.pch_key,
                        .pch_header = c.pch_header});
            }

            // 只构建被消费者引用的 producer。命令侧的引用面经唯一判定点
            // （resolve_pch_consumer：cdb 令牌识别与旁车记录合并）得出；
            // 旁车记录自身的引用声明全量保留——其 TU 可能不在 discovery
            // （根过滤外），producer 的引用不能因命令缺席而丢失。
            for (const CompileCommand& c : discovery)
            {
                const cg::clang::detail::SidecarPchFacts* facts = nullptr;
                if (const auto it = sidecar_by_file.find(fold(c.file));
                    it != sidecar_by_file.end())
                {
                    facts = &it->second;
                }
                const cg::clang::detail::PchConsumerVerdict verdict =
                    cg::clang::detail::resolve_pch_consumer(c, facts);
                if (verdict.use && !verdict.path.empty())
                {
                    referenced[fold(verdict.path)] = true;
                }
            }
            for (const detail::SidecarConsumer& c : sidecar_consumers)
            {
                referenced[fold(c.pch_key)] = true;
            }
        }

    } // namespace detail
} // namespace cg::clang
