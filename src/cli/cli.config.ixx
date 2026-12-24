/**
 * @module cg.cli.config
 *
 * @brief `ccg config` 命令（逐库钉住与设置的 get/set/unset 清单）。
 *
 * @internal
 * 曾为实现单元；模块布局扩展改为接口模块——无 BMI 单元触发 C2801 的规避
 * 手法随之退役（cmake/CcgC2801Workaround.cmake 持有该修复）。
 */
export module cg.cli.config;

import std;
import cg.util;
import cg.db.schema;
import cg.db.store;
import cg.clang.loader;
import cg.clang.capi.api;
import cg.cli.parse.model;
import cg.cli.parse.usage;
import cg.cli.runners.engine;
import cg.cli.layout;

export namespace cg::cli
{

    namespace detail
    {
        namespace fs = std::filesystem;
        namespace json = cg::util::json;

        /**
         * @brief 设置 llvm-path 后打印的忠告文本。
         *
         * 该设置对整库全局：库中每个结果都由先前的引擎产出，须触发重建
         * （已批准的设计：忠告点名 `ccg index --full`）。
         */
        [[nodiscard]]
        auto llvm_path_set_advisory(std::string_view path) -> std::string
        {
            return std::format(
                "ccg: llvm-path set to {}. This setting is global for the "
                "database: every result in it was produced by the previous "
                "engine. Trigger a rebuild - `ccg index --full` now, or the next "
                "plain `ccg index` (it detects the engine change and forces a "
                "full re-index itself).",
                path);
        }

        /**
         * @brief 取消 llvm-path 后打印的忠告文本：引擎解析回落到发现链；
         *        全局设置后果同上面的 set 变体。
         */
        [[nodiscard]]
        auto llvm_path_unset_advisory() -> std::string_view
        {
            return "ccg: llvm-path cleared; engine resolution falls back to "
                   "$CCG_LLVM_ROOT, then PATH discovery. If that resolves a "
                   "different engine than before, every result in this database "
                   "was produced by the previous one - trigger a rebuild - "
                   "`ccg index --full` now, or the next plain `ccg index` (it "
                   "detects the engine change and forces a full re-index "
                   "itself).";
        }

        /**
         * @brief 一个配置键在命令行与库元数据表里各自的名字。
         */
        struct KeyInfo
        {
            const char* cli;
            const char* meta;
        };

        /**
         * @brief `ccg config` 认得的全部键。
         */
        inline constexpr KeyInfo CONFIG_KEYS[] = {
            {.cli = "llvm-path", .meta = "llvm_path"},
            {.cli = "update-lease-ms", .meta = "update_lease_ms"},
            {.cli = "update-busy-timeout-ms", .meta = "update_busy_timeout_ms"},
            {.cli = "msbuild-refresh-debounce-ms",
             .meta = "msbuild_refresh_debounce_ms"},
            {.cli = "index-jobs", .meta = "index_jobs"},
            {.cli = "clang-compile-flags", .meta = "clang_compile_flags"},
            {.cli = "index-drain-rounds", .meta = "index_drain_rounds"},
            {.cli = "index-drain-budget-ms", .meta = "index_drain_budget_ms"},
        };

        /**
         * @brief 按命令行键名查已知键表。
         *
         * @return 命中时指向表项；不是已知键时为空指针。
         */
        [[nodiscard]]
        auto key_info(const std::string& key) -> const KeyInfo*
        {
            for (const KeyInfo& k : CONFIG_KEYS)
            {
                if (key == k.cli)
                {
                    return &k;
                }
            }
            return nullptr;
        }

        /**
         * @brief 按命令行键名取已知键表的表项；不是已知键时抛用法错误。
         */
        [[nodiscard]]
        auto check_key(const std::string& key, std::string_view usage)
            -> const KeyInfo&
        {
            if (const KeyInfo* k = key_info(key))
            {
                return *k;
            }
            throw UsageError{
                std::format(
                    "unknown config key '{}' (known keys: llvm-path, "
                    "update-lease-ms, update-busy-timeout-ms, "
                    "msbuild-refresh-debounce-ms, index-jobs, "
                    "clang-compile-flags, index-drain-rounds, "
                    "index-drain-budget-ms)",
                    key),
                usage};
        }

        /**
         * @brief 配置键的展示值：库内值缺失时以默认值占位显示。
         */
        inline auto knob_value_text(
            cg::db::GraphStore& store,
            const char*         meta_key,
            std::int64_t        fallback) -> std::string
        {
            const auto raw = store.meta(meta_key);
            if (!raw.has_value())
            {
                return std::format("{} (default)", fallback);
            }
            return *raw;
        }

        /**
         * @brief `ccg config` 的一次调用：抄下的调用、动作名、用法块与三个
         *        动作旗标；用法校验与布局发现填完它之后才分派动作。
         */
        class ConfigRequest
        {
        public:
            Invocation       inv;
            std::string      action;
            std::string_view usage;
            bool             is_set = false;
            bool             is_get = false;
            bool             is_unset = false;

            /** @brief 抄下调用，认出动作名，取用法块与三个动作旗标。 */
            explicit ConfigRequest(const Invocation& inv_in);

            /**
             * @brief 动作、操作数计数与键名的用法校验。
             *
             * @internal 必须先于布局发现：坏形状必须是退出 2 的用法错误，绝不
             *           先撞上"库缺失"的运行时错误。
             */
            auto validate_usage() -> void;

            /**
             * @brief 布局发现，把库路径、配置名与产出根填进调用。
             *
             * @internal set 会创建库：显式 --config 的配置目录尚无 ccg.db 也
             *           放行（布局发现的宽容面只在创建型动作上打开）。
             */
            auto resolve_layout() -> void;
        };

        ConfigRequest::ConfigRequest(const Invocation& inv_in) : inv(inv_in)
        {
            action = inv.positional.front();
            usage = usage_for(Invocation::Cmd::Config);
            is_set = action == "set";
            is_get = action == "get";
            is_unset = action == "unset" || action == "clear";
        }

        auto ConfigRequest::validate_usage() -> void
        {
            if (!is_get && !is_set && !is_unset)
            {
                throw UsageError{
                    std::format(
                        "config action must be get, set, or "
                        "unset (got '{}')",
                        action),
                    usage};
            }
            if (is_get && inv.positional.size() > 2)
            {
                throw UsageError{"config get takes at most one key", usage};
            }
            if (is_set && inv.positional.size() != 3)
            {
                throw UsageError{
                    "config set needs a key and a value: config set llvm-path "
                    "<prefix-or-libclang-file>",
                    usage};
            }
            if (is_unset && inv.positional.size() != 2)
            {
                throw UsageError{
                    "config unset needs a key: config unset llvm-path",
                    usage};
            }
            if (is_set || is_unset)
            {
                (void)check_key(inv.positional[1], usage);
            }
            if (is_get && inv.positional.size() == 2)
            {
                (void)check_key(inv.positional[1], usage);
            }
        }

        auto ConfigRequest::resolve_layout() -> void
        {
            const LayoutChoice choice =
                layout::resolve_query_layout(inv, is_set);
            inv.db_path = choice.db;
            inv.config_name = choice.config;
            inv.layout_root = choice.root;
        }

        /**
         * @brief `ccg config get` 的读数：只读打开库，记下库内引擎钉、库内
         *        记录的引擎身份与当前环境解析出的引擎，再按请求的键输出。
         *
         * @internal engine_mismatch 是库内记录的引擎与当前环境解析出的引擎
         *           不一致的标记；want_ 开头的旗标各管一项要不要输出；
         *           jobs_value 是并发上限的展示值。
         */
        class ConfigReport
        {
        public:
            cg::db::GraphStore         store;
            std::optional<std::string> configured;
            std::optional<std::string> recorded_path;
            std::optional<std::string> recorded_version;
            std::string                engine_path = "(unresolved)";
            std::string                engine_version = "(unresolved)";
            bool                       engine_mismatch = false;
            bool                       want_engine = false;
            bool                       want_lease = false;
            bool                       want_busy = false;
            bool                       want_debounce = false;
            bool                       want_jobs = false;
            bool                       want_flags = false;
            bool                       want_drain_rounds = false;
            bool                       want_drain_budget = false;
            std::string                jobs_value;

            /**
             * @brief 只读打开库，读出引擎钉与库内记录的引擎身份。
             *
             * @internal 库内记录引擎（权威）：上次索引运行实际加载并落库的身份
             *           （llvm_engine_path / llvm_version）。与"当前环境解析
             *           结果"分行显示——发现链（PATH）会盖过库内旧引擎，两者
             *           不一致时裸跑 index 会换引擎并触发全量重建，
             *           必须醒目警告。
             */
            explicit ConfigReport(const Invocation& inv);

            /**
             * @brief 解析并加载当前环境的引擎；与库内记录不一致时告警。
             *
             * @internal 引擎解析或加载失败不致命：路径留在"未解析"，
             *           版本一栏记下失败原因；引擎已丢失的库仍必须可读。
             */
            auto resolve_engine() -> void;

            /**
             * @brief 按点名的键定下要输出的各项（没点名时全部输出），并取
             *        并发上限的展示值。
             */
            auto select_keys(const KeyInfo* only) -> void;

            /**
             * @brief 并发上限的展示值：未配置时显示默认 0 并点明其含义（自动
             *        按核），与毫秒旋钮的 "N (default)" 同款、文案按本键语义
             *        替换。
             */
            [[nodiscard]]
            auto jobs_value_text() -> std::string;

            /** @brief JSON 形态的输出：一行一个对象。 */
            auto print_json() -> void;

            /** @brief 文本形态的输出：每个键一行，引擎一项四行。 */
            auto print_text() -> void;
        };

        ConfigReport::ConfigReport(const Invocation& inv)
            : store(open_store_read(inv))
        {
            configured = configured_llvm_path(store);
            recorded_path = store.meta("llvm_engine_path");
            recorded_version = store.meta("llvm_version");
        }

        auto ConfigReport::resolve_engine() -> void
        {
            try
            {
                const std::string resolved = cg::clang::engine::resolve_library(
                    configured.value_or(std::string{}));
                cg::clang::load_clang_library(resolved);
                engine_path = resolved;
                engine_version = cg::clang::libclang_version();
            }
            catch (const std::exception& e)
            {
                engine_version = std::string{"(load failed) "} + e.what();
            }
            const bool engine_loaded = engine_path != "(unresolved)";
            engine_mismatch = engine_loaded && recorded_path.has_value()
                              && (*recorded_path != engine_path
                                  || recorded_version.value_or(std::string{})
                                         != engine_version);
            if (engine_mismatch)
            {
                std::println(
                    std::cerr,
                    "ccg: warning: the recorded engine ({} {}) differs "
                    "from what this environment now resolves ({} {}) - "
                    "a bare `ccg index` will load the new engine and "
                    "force a FULL re-index (engine change = worldview "
                    "change)",
                    *recorded_path,
                    recorded_version.value_or(std::string{"<unknown>"}),
                    engine_path,
                    engine_version);
            }
        }

        auto ConfigReport::select_keys(const KeyInfo* only) -> void
        {
            want_engine =
                only == nullptr || only->meta == std::string_view{"llvm_path"};
            want_lease = only == nullptr
                         || only->meta == std::string_view{"update_lease_ms"};
            want_busy =
                only == nullptr
                || only->meta == std::string_view{"update_busy_timeout_ms"};
            want_debounce =
                only == nullptr
                || only->meta
                       == std::string_view{"msbuild_refresh_debounce_ms"};
            want_jobs =
                only == nullptr || only->meta == std::string_view{"index_jobs"};
            want_flags =
                only == nullptr
                || only->meta == std::string_view{"clang_compile_flags"};
            want_drain_rounds =
                only == nullptr
                || only->meta == std::string_view{"index_drain_rounds"};
            want_drain_budget =
                only == nullptr
                || only->meta == std::string_view{"index_drain_budget_ms"};
            jobs_value = jobs_value_text();
        }

        auto ConfigReport::jobs_value_text() -> std::string
        {
            const auto raw = store.meta("index_jobs");
            if (!raw.has_value())
            {
                return std::format(
                    "{} (default, auto by cores)",
                    cg::db::default_index_jobs);
            }
            return *raw;
        }

        auto ConfigReport::print_json() -> void
        {
            json::Object o;
            if (want_engine)
            {
                o.set(
                    "llvm-path",
                    configured.value_or(std::string{"(default)"}));
                if (recorded_path.has_value())
                {
                    o.set("recordedEngine", *recorded_path);
                    o.set(
                        "recordedVersion",
                        recorded_version.value_or(std::string{"<unknown>"}));
                }
                else
                {
                    o.set("recordedEngine", "(not indexed yet)");
                }
                o.set("engine", engine_path);
                o.set("version", engine_version);
                o.set("engineMismatch", engine_mismatch);
            }
            if (want_lease)
            {
                o.set(
                    "update-lease-ms",
                    knob_value_text(
                        store,
                        "update_lease_ms",
                        cg::db::default_update_lease_ms));
            }
            if (want_busy)
            {
                o.set(
                    "update-busy-timeout-ms",
                    knob_value_text(
                        store,
                        "update_busy_timeout_ms",
                        cg::db::default_update_busy_timeout_ms));
            }
            if (want_debounce)
            {
                o.set(
                    "msbuild-refresh-debounce-ms",
                    knob_value_text(
                        store,
                        "msbuild_refresh_debounce_ms",
                        cg::db::default_msbuild_refresh_debounce_ms));
            }
            if (want_jobs)
            {
                o.set("index-jobs", jobs_value);
            }
            if (want_flags)
            {
                const auto raw = store.meta("clang_compile_flags");
                o.set(
                    "clang-compile-flags",
                    raw.value_or(std::string{"(none)"}));
            }
            if (want_drain_rounds)
            {
                o.set(
                    "index-drain-rounds",
                    knob_value_text(
                        store,
                        "index_drain_rounds",
                        std::int64_t{8}));
            }
            if (want_drain_budget)
            {
                o.set(
                    "index-drain-budget-ms",
                    knob_value_text(
                        store,
                        "index_drain_budget_ms",
                        std::int64_t{300'000}));
            }
            std::println("{}", json::stringify(std::move(o)));
        }

        auto ConfigReport::print_text() -> void
        {
            if (want_engine)
            {
                std::println(
                    "llvm-path: {}",
                    configured.value_or(
                        std::string{"(unset - default resolution)"}));
                std::println(
                    "recorded engine: {}",
                    recorded_path.has_value()
                        ? std::format(
                              "{} ({})",
                              *recorded_path,
                              recorded_version.value_or(
                                  std::string{"<unknown>"}))
                        : std::string{"(not indexed yet)"});
                std::println("engine:    {}", engine_path);
                std::println("version:   {}", engine_version);
            }
            if (want_lease)
            {
                std::println(
                    "update-lease-ms: {}",
                    knob_value_text(
                        store,
                        "update_lease_ms",
                        cg::db::default_update_lease_ms));
            }
            if (want_busy)
            {
                std::println(
                    "update-busy-timeout-ms: {}",
                    knob_value_text(
                        store,
                        "update_busy_timeout_ms",
                        cg::db::default_update_busy_timeout_ms));
            }
            if (want_debounce)
            {
                std::println(
                    "msbuild-refresh-debounce-ms: {}",
                    knob_value_text(
                        store,
                        "msbuild_refresh_debounce_ms",
                        cg::db::default_msbuild_refresh_debounce_ms));
            }
            if (want_jobs)
            {
                std::println("index-jobs: {}", jobs_value);
            }
            if (want_flags)
            {
                const auto raw = store.meta("clang_compile_flags");
                std::println(
                    "clang-compile-flags: {}",
                    raw.value_or(std::string{"(none)"}));
            }
            if (want_drain_rounds)
            {
                std::println(
                    "index-drain-rounds: {}",
                    knob_value_text(
                        store,
                        "index_drain_rounds",
                        std::int64_t{8}));
            }
            if (want_drain_budget)
            {
                std::println(
                    "index-drain-budget-ms: {}",
                    knob_value_text(
                        store,
                        "index_drain_budget_ms",
                        std::int64_t{300'000}));
            }
        }

        /**
         * @brief `ccg config set` 的写入：抄下的调用、要写的键与值，
         *        以及它们的键表项；按键的种类各自校验、建库打开、比较旧值、
         *        写库并报告。
         */
        class ConfigWrite
        {
        public:
            Invocation       inv;
            std::string      key;
            std::string      value;
            KeyInfo          k;
            std::string_view usage;

            /** @brief 抄下调用，取出要写的键与值，认出键表项。 */
            ConfigWrite(const Invocation& inv_in, std::string_view usage_in);

            /**
             * @brief 按键分派到对应的写入；三种专门的键之外都是数值键。
             *
             * @return 退出码 0。
             */
            [[nodiscard]]
            auto run() -> int;

            /**
             * @brief 写引擎钉 llvm-path：路径必须存在，规范化后入库；值没变
             *        时只提示。
             */
            [[nodiscard]]
            auto set_llvm_path() -> int;

            /**
             * @brief 写注入旗标 clang-compile-flags。
             *
             * @internal 字符串键：按原样存（空格切分发生在消费侧的重放层注入，
             *           与 --clang-compile-flags 的引号感知切词同一实现）。
             *           空值没有含义——清空走 unset。
             */
            [[nodiscard]]
            auto set_compile_flags() -> int;

            /**
             * @brief 写并发上限 index-jobs。
             *
             * @internal 并发上限键：与毫秒旋钮同一严格解析纪律（全串纯数字、
             *           荒谬大数拒绝、错误文案带原始输入——绝不静默吞尾），
             *           但语义分支：0 合法（显式回自动），1-64 生效；毫秒文案
             *           不适用。累加中超 64 提前钳制（与 cli.parse 的
             *           --jobs 解析体同款）。
             */
            [[nodiscard]]
            auto set_index_jobs() -> int;

            /**
             * @brief 写数值键：全串必须是正整数。
             *
             * @internal 数值键（毫秒旋钮）是用户手敲输入，与命令行数字选项
             *           （cli.parse 的 --jobs/--top 族）同一严格语义：全串必须
             *           纯数字——正号、前导空白、小数点、尾垃圾
             *           （"5000abc"）、科学计数（"1e5"）、千分位（"12,000"）
             *           一律报错且绝不写库（此前宽容 atoll 会静默吞尾把 "1e5"
             *           存成 1）。溢出串与零同理；错误文案带原始输入值，方便
             *           用户照着改。
             */
            [[nodiscard]]
            auto set_numeric_key() -> int;
        };

        ConfigWrite::ConfigWrite(
            const Invocation& inv_in,
            std::string_view  usage_in)
            : inv(inv_in), usage(usage_in)
        {
            key = inv.positional[1];
            value = inv.positional[2];
            k = check_key(key, usage);
        }

        auto ConfigWrite::run() -> int
        {
            if (key == "llvm-path")
            {
                return set_llvm_path();
            }
            if (key == "clang-compile-flags")
            {
                return set_compile_flags();
            }
            if (key == "index-jobs")
            {
                return set_index_jobs();
            }
            return set_numeric_key();
        }

        auto ConfigWrite::set_llvm_path() -> int
        {
            std::error_code ec;
            // value 与旧库中的 llvm_path 均是系统窄字符。先按原生路径解码，
            // 再规范化 UTF-8，避免把双字节字符中的 0x5c 当成反斜杠。
            const fs::path  abs = fs::absolute(fs::path{value}, ec);
            if (ec || !fs::exists(abs, ec))
            {
                throw std::runtime_error(
                    std::format(
                        "llvm-path '{}' does not exist (expected an LLVM prefix "
                        "or the libclang library file)",
                        cg::util::platform::native_to_utf8(value)));
            }
            const std::string norm = cg::clang::engine::detail::normalized(abs);
            cg::db::GraphStore store = open_store_create(inv);
            if (const auto old = configured_llvm_path(store);
                old.has_value() && *old == norm)
            {
                std::println(
                    std::cerr,
                    "ccg: llvm-path already {} (no change)",
                    norm);
                return 0;
            }
            store.set_meta(
                "llvm_path",
                cg::util::platform::fs_path_from_utf8(norm).string());
            std::println(std::cerr, "{}", llvm_path_set_advisory(norm));
            if (inv.json)
            {
                json::Object o;
                o.set("llvm-path", norm);
                o.set("advisory", llvm_path_set_advisory(norm));
                std::println("{}", json::stringify(std::move(o)));
            }
            return 0;
        }

        auto ConfigWrite::set_compile_flags() -> int
        {
            if (value.empty())
            {
                throw UsageError{
                    "clang-compile-flags needs the flags text (e.g. "
                    "`ccg config set clang-compile-flags \"-DFOO "
                    "-isystem <vendor>/include\"`; use `config unset "
                    "clang-compile-flags` to clear)",
                    usage};
            }
            cg::db::GraphStore store = open_store_create(inv);
            if (const auto old = store.meta("clang_compile_flags");
                old.has_value() && *old == value)
            {
                std::println(
                    std::cerr,
                    "ccg: clang-compile-flags already set to "
                    "'{}' (no change)",
                    value);
                return 0;
            }
            store.set_meta("clang_compile_flags", value);
            std::println(
                std::cerr,
                "ccg: clang-compile-flags = '{}'\n"
                "ccg: every replayed argv changes - the next "
                "`ccg index`/`ccg msbuild` re-parses the "
                "database (argv digest mismatch)",
                value);
            if (inv.json)
            {
                json::Object o;
                o.set("clang-compile-flags", value);
                std::println("{}", json::stringify(std::move(o)));
            }
            return 0;
        }

        auto ConfigWrite::set_index_jobs() -> int
        {
            if (value.empty()
                || !std::ranges::all_of(
                    value,
                    [](char c) { return c >= '0' && c <= '9'; }))
            {
                throw std::runtime_error(
                    std::format(
                        "index-jobs expects 0 (auto) or an integer between "
                        "1 and 64 (got '{}')",
                        value));
            }
            unsigned long long parsed = 0;
            for (const char c : value)
            {
                parsed = parsed * 10 + static_cast<unsigned long long>(c - '0');
                if (parsed > 64ull)
                {
                    break;
                }
            }
            if (parsed > 64ull)
            {
                throw std::runtime_error(
                    std::format(
                        "index-jobs expects 0 (auto) or an integer between "
                        "1 and 64 (got '{}')",
                        value));
            }
            const std::string  norm = std::to_string(parsed);
            cg::db::GraphStore store = open_store_create(inv);
            if (const auto old = store.meta(k.meta);
                old.has_value() && *old == norm)
            {
                std::println(
                    std::cerr,
                    "ccg: index-jobs already {} (no change)",
                    norm);
                return 0;
            }
            store.set_meta(k.meta, norm);
            std::println(
                std::cerr,
                "ccg: index-jobs = {}{}",
                norm,
                parsed == 0 ? std::string{" (auto by cores)"}
                            : std::format(
                                  " (workers for the module-BMI "
                                  "build and the parse pool of "
                                  "index/update/msbuild)"));
            if (inv.json)
            {
                json::Object o;
                o.set("index-jobs", norm);
                std::println("{}", json::stringify(std::move(o)));
            }
            return 0;
        }

        auto ConfigWrite::set_numeric_key() -> int
        {
            if (value.empty()
                || !std::ranges::all_of(
                    value,
                    [](char c) { return c >= '0' && c <= '9'; }))
            {
                throw std::runtime_error(
                    std::format(
                        "{} expects a positive number of milliseconds (got '{}')",
                        key,
                        value));
            }
            std::int64_t parsed = 0;
            bool         overflow = false;
            for (const char c : value)
            {
                const int digit = c - '0';
                if (parsed
                    > (std::numeric_limits<std::int64_t>::max() - digit) / 10)
                {
                    overflow = true;
                    break;
                }
                parsed = parsed * 10 + digit;
            }
            if (overflow || parsed <= 0)
            {
                throw std::runtime_error(
                    std::format(
                        "{} expects a positive number of milliseconds (got '{}')",
                        key,
                        value));
            }
            cg::db::GraphStore store = open_store_create(inv);
            store.set_meta(k.meta, std::to_string(parsed));
            std::println(std::cerr, "ccg: {} = {} ms", key, parsed);
            if (inv.json)
            {
                json::Object o;
                o.set(key, parsed);
                std::println("{}", json::stringify(std::move(o)));
            }
            return 0;
        }

        /**
         * @brief `ccg config unset`（别名 clear）：键没配置时只提示；
         *        否则删掉元数据行并报告回到默认值。
         *
         * @return 退出码 0。
         */
        [[nodiscard]]
        auto unset_config(const Invocation& inv, std::string_view usage) -> int
        {
            const KeyInfo&     k = check_key(inv.positional[1], usage);
            cg::db::GraphStore store = open_store_read(inv);
            if (!store.meta(k.meta).has_value())
            {
                std::println(
                    std::cerr,
                    "ccg: no {} configured (already on the default)",
                    k.cli);
                return 0;
            }
            store.erase_meta(k.meta);
            if (k.cli == std::string_view{"llvm-path"})
            {
                std::println(std::cerr, "{}", llvm_path_unset_advisory());
                if (inv.json)
                {
                    json::Object o;
                    o.set("llvm-path", "(default)");
                    o.set("advisory", llvm_path_unset_advisory());
                    std::println("{}", json::stringify(std::move(o)));
                }
            }
            else
            {
                std::println(std::cerr, "ccg: {} back to default", k.cli);
                if (inv.json)
                {
                    json::Object o;
                    o.set(k.cli, "(default)");
                    std::println("{}", json::stringify(std::move(o)));
                }
            }
            return 0;
        }

        /**
         * @brief `ccg config` 运行器：get / set / unset。
         *
         * @internal
         * 已知键：llvm-path（引擎世界观）、两个 `ccg update` 协调旋钮
         * （update_lease_ms / update_busy_timeout_ms，排队租约协议）与
         * clang-compile-flags（重放层注入旗标，字符串 值），各自存于自己的 meta
         * 键下，未设置时用 schema 默认值。get 分支
         * 分行显示库内记录引擎（权威——上次索引实际加载的身份）与当前环境
         * 解析结果，两者不一致时醒目警告"裸跑 index 会换引擎触发全量重建"
         * （发现链上 PATH 会盖过库内引擎）。加载为尽力而为：引擎已丢失的库
         * 仍必须可读。协调旋钮为正整数毫秒；并发上限旋钮（index-jobs）为
         * 0（显式回自动）或 1-64。
         */
        inline auto run_config(const Invocation& inv_in) -> int
        {
            if (inv_in.positional.empty())
            {
                throw UsageError{
                    "config needs an action: get, set, or unset",
                    usage_for(Invocation::Cmd::Config)};
            }
            ConfigRequest request{inv_in};
            request.validate_usage();
            request.resolve_layout();
            if (request.action == "get")
            {
                const KeyInfo* only = nullptr;
                if (request.inv.positional.size() == 2)
                {
                    only = &check_key(request.inv.positional[1], request.usage);
                }
                ConfigReport report{request.inv};
                report.resolve_engine();
                report.select_keys(only);
                if (request.inv.json)
                {
                    report.print_json();
                    return 0;
                }
                report.print_text();
                return 0;
            }
            if (request.action == "set")
            {
                ConfigWrite write{request.inv, request.usage};
                return write.run();
            }
            if (request.action == "unset" || request.action == "clear")
            {
                return unset_config(request.inv, request.usage);
            }
            // 前置用法校验已保证动作必为 get/set/unset/clear 之一，三支全覆盖。
            std::unreachable();
        }
    } // namespace detail

} // namespace cg::cli
