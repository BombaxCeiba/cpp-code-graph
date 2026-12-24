/**
 * @module cg.msbuild.eval.host
 *
 * @brief Windows 上通过 vswhere 查找 VS 安装目录，并通过 CLR4 调用
 *        MsbuildEval。其他平台只返回不可用的诊断。
 *
 * VS 自带的 Microsoft.Build.dll 面向 net472，因此只用 51 线的 CLR4，
 * 不尝试 Select-String 的其他候选。cshost::try_open_msbuild_eval 建立
 * 会话，失败时带回错误码供重试与诊断。缺少垫片或 CLR 无法启动时，
 * evaluate 返回失败原因，调用方保留已有数据。
 *
 * 事件流协议（垫片侧 MsbuildEval 类）：每工程先 progress（求值结论行）
 * 后 project（工程终态载荷：top_props/cl_item_definition/tus/import_closure），
 * 末事件 summary 是协议完成标志。本模块只把求值元数据过桥拿到结构化
 * 形态；argv 组装是组装器（cg.msbuild.compose）的职责，不在此层。
 *
 * 看门狗（进程内同步调用无法硬杀）：每次通道调用在工作线程执行、会话
 * 线程限时等待（CCG_EVAL_TIMEOUT_MS 可配，默认 300 秒——金标 4.5 秒 /
 * 59 工程锚的 66 倍余量）；超时放弃等待并 abandon 会话（此后不拆除——
 * 垫片孤儿线程仍在使用对象，拆除等于对托管对象的 use-after-free，
 * 对象与孤儿线程一起活到进程退出）。
 */
export module cg.msbuild.eval.host;

import std;
import cg.msbuild.eval.model;

#if defined(_WIN32)
import cg.util;
import cg.util.cstd;
import cg.util.cshost;
import cg.msbuild.pipeline.hostfind;

namespace cg::msbuild::eval::host
{
    namespace
    {
        /** Begin 请求 JSON（json 门面构造；载荷键序对齐垫片侧解析）。 */
        [[nodiscard]]
        auto build_begin_payload(const EvalRequest& req) -> std::string
        {
            namespace json = cg::util::json;
            json::Array projects;
            for (const EvalProjectIn& p : req.projects)
            {
                json::Object entry;
                entry.set("name", p.name);
                entry.set("vcxproj", p.vcxproj);
                entry.set("guid", p.guid);
                entry.set("cfg", p.cfg);
                entry.set("plat", p.plat);
                entry.set("build", p.build);
                projects.add(std::move(entry));
            }
            json::Object root;
            root.set("schema", 1);
            root.set("solution", req.solution);
            root.set("config", req.config);
            root.set("platform", req.platform);
            root.set("vs_root", req.vs_root);
            root.set("vc_targets", req.vc_targets);
            root.set("vs_version", req.vs_version);
            root.set("projects", std::move(projects));
            return json::stringify(std::move(root));
        }

        /** 看门狗预算：CCG_EVAL_TIMEOUT_MS（毫秒，正值生效）；默认
         *  300 秒。 */
        [[nodiscard]]
        auto timeout_budget() -> std::chrono::milliseconds
        {
            using std::chrono::milliseconds;
            if (const std::optional<std::string> raw =
                    cg::util::cstd::get_env("CCG_EVAL_TIMEOUT_MS");
                raw.has_value() && !raw->empty())
            {
                try
                {
                    const long long v = std::stoll(*raw);
                    if (v > 0)
                    {
                        return milliseconds{v};
                    }
                }
                catch (const std::exception&)
                {
                    // 非数值覆盖：按默认预算（不因配置笔误放大等待）。
                }
            }
            return milliseconds{300'000};
        }

        /**
         * 值语义的通道调用载荷（孤儿线程自持：超时放弃等待后线程仍在
         * 跑，全部引用必须自持有——span/string_view 禁止跨线程存续）。
         */
        struct CallPack
        {
            cg::util::cshost::CsRef session; // 拷贝 = AddRef（线程安全）
            std::string             method;
            std::vector<std::pair<std::string, std::string>> args;
        };

        /**
         * 工作线程执行通道调用、会话线程限时等待。正常返回调用结果；
         * 超时返回 std::nullopt（工作线程 detach 成孤儿——其通道调用
         * 继续跑至完成或进程退出，垫片对象经 abandon 短路保留）。
         */
        auto watched_call(
            CallPack                              pack,
            std::chrono::steady_clock::time_point deadline)
            -> std::optional<cg::util::cshost::ObjOutcome>
        {
            std::promise<cg::util::cshost::ObjOutcome> promise;
            std::future<cg::util::cshost::ObjOutcome>  future =
                promise.get_future();
            std::thread worker(
                [pack = std::move(pack), promise = std::move(promise)]() mutable
                {
                    std::vector<cg::util::cshost::ObjArg> argv;
                    argv.reserve(pack.args.size());
                    for (const auto& [name, value] : pack.args)
                    {
                        argv.push_back({name, value});
                    }
                    promise.set_value(pack.session.call(pack.method, argv));
                });
            if (future.wait_until(deadline) == std::future_status::ready)
            {
                worker.join();
                return future.get();
            }
            worker.detach(); // 孤儿线程：设计记档成本（无正确性影响）
            return std::nullopt;
        }

        /** project 事件 JSON → 结构化产物（解析失败按坏行处理）。 */
        [[nodiscard]]
        auto parse_project_event(
            const std::string&               payload,
            const cg::util::json::ValueView& root) -> EvalProjectOut
        {
            namespace json = cg::util::json;
            EvalProjectOut p;
            p.raw_json = payload;
            const auto str = [&root](std::string_view key) -> std::string
            {
                const auto v = root.get(key);
                if (!v || !v->is_string())
                {
                    return {};
                }
                return std::string{*v->as_string()};
            };
            p.name = str("name");
            p.guid = str("guid");
            p.vcxproj = str("vcxproj");
            p.active_cfg = str("active_cfg");
            p.active_platform = str("active_platform");
            if (const auto b = root.get("build_in_solution"); b && b->is_bool())
            {
                p.build_in_solution = *b->as_bool();
            }
            if (const auto d = root.get("degraded_missing_imports");
                d && d->is_bool())
            {
                p.degraded_missing_imports = *d->as_bool();
            }
            p.error = str("error");
            if (const auto tp = root.get("top_props"); tp && tp->is_object())
            {
                if (const auto v = tp->get("PlatformToolset");
                    v && v->is_string())
                {
                    p.platform_toolset = std::string{*v->as_string()};
                }
            }
            if (const auto def = root.get("cl_item_definition");
                def && def->is_object())
            {
                if (const auto v = def->get("LanguageStandard");
                    v && v->is_string())
                {
                    p.language_standard = std::string{*v->as_string()};
                }
                if (const auto v = def->get("PreprocessorDefinitions");
                    v && v->is_string())
                {
                    p.defines = std::string{*v->as_string()};
                }
            }
            if (const auto tus = root.get("tus"); tus && tus->is_array())
            {
                const std::size_t n = tus->size();
                p.tus.reserve(n);
                for (std::size_t i = 0; i < n; ++i)
                {
                    const auto it = tus->at(i);
                    if (!it || !it->is_object())
                    {
                        continue;
                    }
                    EvalTu tu;
                    if (const auto v = it->get("file"); v && v->is_string())
                    {
                        tu.file = std::string{*v->as_string()};
                    }
                    if (const auto v = it->get("abs"); v && v->is_string())
                    {
                        tu.abs = std::string{*v->as_string()};
                    }
                    if (const auto v = it->get("excluded_from_build");
                        v && v->is_string())
                    {
                        tu.excluded_from_build = std::string{*v->as_string()};
                    }
                    p.tus.push_back(std::move(tu));
                }
            }
            if (const auto c = root.get("tu_count"); c && c->is_number())
            {
                if (const auto v = c->as_int())
                {
                    p.tu_count = static_cast<std::size_t>(*v);
                }
            }
            if (const auto closure = root.get("import_closure");
                closure && closure->is_array())
            {
                const std::size_t n = closure->size();
                p.import_closure.reserve(n);
                for (std::size_t i = 0; i < n; ++i)
                {
                    const auto it = closure->at(i);
                    if (!it || !it->is_string())
                    {
                        continue;
                    }
                    p.import_closure.push_back(std::string{*it->as_string()});
                }
            }
            return p;
        }
    } // namespace
} // namespace cg::msbuild::eval::host

export namespace cg::msbuild::eval::host
{
    /** @brief 与 MSBuild 和 cl 的发现共用 vswhere 的定位和子进程捕获。 */
    [[nodiscard]]
    auto vswhere_installation_path() -> std::string
    {
        const auto result = cg::msbuild::detail::run_capture(
            cg::msbuild::detail::resolve_vswhere(),
            L"-latest -products * -property installationPath");
        if (!result.started || result.exit_code != 0)
        {
            return {};
        }
        return cg::msbuild::detail::first_output_line(result.out);
    }

    [[nodiscard]]
    auto evaluate(const EvalRequest& request) -> EvalOutcome
    {
        namespace plat = cg::util::platform;
        EvalOutcome out;
        namespace cshost = cg::util::cshost;
        std::expected<cshost::CsRef, std::int32_t> opened =
            cshost::try_open_msbuild_eval(
                plat::widen_utf8(request.assembly_dir));
        if (!opened)
        {
            // 开门失败带着真实错误码回来。失败后重试一次：首次装载
            // CLR 与引擎装配的暂时性失败会自愈；仍失败则错误码进诊断。
            opened = cshost::try_open_msbuild_eval(
                plat::widen_utf8(request.assembly_dir));
        }
        if (!opened)
        {
            out.error = std::format(
                "MsbuildEval session open failed, rc={} detail={}",
                opened.error(),
                std::string_view{
                    cshost::face_detail(cshost::Face::Evaluation)});
            return out;
        }
        cshost::CsRef session = std::move(*opened);

        const auto deadline =
            std::chrono::steady_clock::now() + timeout_budget();

        const std::string begin_json = build_begin_payload(request);
        CallPack          begin_pack;
        begin_pack.session = session;
        begin_pack.method = "Begin";
        begin_pack.args.emplace_back("request", begin_json);
        std::optional<cshost::ObjOutcome> begin =
            watched_call(std::move(begin_pack), deadline);
        if (!begin.has_value())
        {
            session.abandon();
            out.timed_out = true;
            out.error = "eval session timed out in Begin "
                        "(watchdog abandoned; CCG_EVAL_TIMEOUT_MS)";
            return out;
        }
        if (!begin->ok())
        {
            out.error = std::format(
                "Begin failed rc={} payload={}",
                begin->rc,
                begin->payload);
            return out;
        }

        for (;;)
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                session.abandon();
                out.timed_out = true;
                out.error = "eval session timed out (watchdog abandoned; "
                            "CCG_EVAL_TIMEOUT_MS)";
                return out;
            }
            CallPack pack;
            pack.session = session;
            pack.method = "NextEvent";
            std::optional<cshost::ObjOutcome> event =
                watched_call(std::move(pack), deadline);
            if (!event.has_value())
            {
                session.abandon();
                out.timed_out = true;
                out.error = "eval session timed out in NextEvent "
                            "(watchdog abandoned; CCG_EVAL_TIMEOUT_MS)";
                return out;
            }
            if (!event->ok())
            {
                out.error = std::format(
                    "NextEvent failed rc={} payload={}",
                    event->rc,
                    event->payload);
                return out;
            }
            std::optional<cg::util::json::Document> doc;
            try
            {
                doc.emplace(cg::util::json::Document::parse(event->payload));
            }
            catch (const std::exception& ex)
            {
                out.error = std::format(
                    "bad event line ({}): {}",
                    ex.what(),
                    event->payload.substr(
                        0,
                        std::min<std::size_t>(event->payload.size(), 400)));
                return out;
            }
            const cg::util::json::ValueView root = doc->root();
            const auto                      type = root.get("type");
            if (!type || !type->is_string())
            {
                out.error =
                    "event line missing type field: "
                    + event->payload.substr(
                        0,
                        std::min<std::size_t>(event->payload.size(), 400));
                return out;
            }
            const std::string_view kind = *type->as_string();
            if (kind == "progress")
            {
                continue; // 进度事件：结论已被随后的 project 事件承载
            }
            if (kind == "project")
            {
                out.projects.push_back(
                    parse_project_event(event->payload, root));
                continue;
            }
            if (kind == "summary")
            {
                out.completed = true;
                if (const auto v = root.get("ok"); v && v->is_number())
                {
                    if (const auto n = v->as_int())
                    {
                        out.ok_projects = static_cast<std::size_t>(*n);
                    }
                }
                if (const auto v = root.get("failed"); v && v->is_number())
                {
                    if (const auto n = v->as_int())
                    {
                        out.failed_projects = static_cast<std::size_t>(*n);
                    }
                }
                if (const auto sc = root.get("self_check");
                    sc && sc->is_object())
                {
                    if (const auto v = sc->get("tu_field_checks");
                        v && v->is_number())
                    {
                        if (const auto n = v->as_int())
                        {
                            out.tu_field_checks = static_cast<std::size_t>(*n);
                        }
                    }
                    if (const auto v = sc->get("mismatches");
                        v && v->is_number())
                    {
                        if (const auto n = v->as_int())
                        {
                            out.mismatches = static_cast<std::size_t>(*n);
                        }
                    }
                }
                return out;
            }
            out.error = std::format("unknown event type '{}'", kind);
            return out;
        }
    }
} // namespace cg::msbuild::eval::host
#else
export namespace cg::msbuild::eval::host
{
    [[nodiscard]]
    auto vswhere_installation_path() -> std::string { return {}; }

    [[nodiscard]]
    auto evaluate(const EvalRequest&) -> EvalOutcome
    {
        EvalOutcome out;
        out.error = "evaluation channel requires the 51-line CLR host "
                    "(Windows only)";
        return out;
    }
} // namespace cg::msbuild::eval::host
#endif
