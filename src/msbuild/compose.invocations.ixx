/**
 * @module cg.msbuild.compose.invocations
 *
 * @brief 求值通道调用清单的合成流程：一次组装、单个工程的载荷、单个
 *        TU 的开关合成，三层各是一个拥有数据的类，由外一层就地构造
 *        并按次序调用。
 *
 * @internal 入口函数 compose_invocations 留在 cg.msbuild.compose（附着在
 *           模块上的声明只能在同一模块的单元里定义），本单元放它用到的
 *           循环层与两个阶段类，名字都在 cg::msbuild::compose::detail；
 *           字段面的小函数来自 cg.msbuild.compose.fields。
 */
export module cg.msbuild.compose.invocations;

import std;
import cg.util;
import cg.util.cstd;
import cg.msbuild.pipeline;  // ProjectCl（逐工程 cl）
import cg.msbuild.translate; // ClInvocation（载荷契约）
import cg.msbuild.eval;      // EvalProjectOut（求值产物）
import cg.msbuild.compose.model;
import cg.msbuild.compose.fields;

export namespace cg::msbuild::compose
{

    namespace detail
    {
        namespace json = cg::util::json;

        /**
         * @brief 按条目名在逐工程 cl 里查找条目（resolve_project_cls 与
         *        求值成员清单同用 enumerate_sln_projects 的 name——同一键）。
         *
         * @return 匹配到的条目；没有时为空指针。
         */
        [[nodiscard]]
        auto find_project_cl(
            const std::vector<ProjectCl>& project_cls,
            const std::string&            name) -> const ProjectCl*
        {
            for (const ProjectCl& e : project_cls)
            {
                if (e.project == name)
                {
                    return &e;
                }
            }
            return nullptr;
        }

        /**
         * @brief 单个工程的载荷：raw_json 的二次解析结果、匹配到的 cl 与
         *        模块感知预扫的结论，供逐个 TU 合成读取。
         *
         * @internal 工程级的过滤（求值失败、未参与构建、匹配不到 cl、
         *           载荷缺字段）都在装载里：各披露一行，本工程整体不参与
         *           组装。
         */
        class ComposeProject
        {
        public:
            /**
             * @brief 过滤并装载一个工程：匹配逐工程 cl，二次解析
             *        raw_json，提炼 itemdef、工程目录、中间目录与 tus[]，
             *        最后做模块感知预扫。
             *
             * @return 本工程是否参与组装。
             */
            [[nodiscard]]
            auto load(
                const eval::EvalProjectOut&   project,
                const std::vector<ProjectCl>& project_cls,
                const DiarySink&              sink) -> bool;

            /**
             * @brief 模块感知预扫：逐个 TU 看显式的 CompileAs 模块位，或
             *        默认编译方式下的模块扩展名。
             *
             * @return 工程内是否存在模块单元。
             */
            [[nodiscard]]
            auto scan_module_aware() const -> bool;

            /** @brief 匹配到的逐工程 cl 条目。 */
            const ProjectCl* pcl = nullptr;
            /** @brief raw_json 的二次解析结果（各视图都指进它）。 */
            std::optional<json::Document> parsed;
            /** @brief cl_item_definition 的视图（itemdef 基线）。 */
            std::optional<json::ValueView> item_definition;
            /** @brief 工程目录（MSBuildProjectDirectory，调用的工作目录）。 */
            std::string project_dir;
            /** @brief 中间目录（IntDir）。 */
            std::string int_dir;
            /** @brief tus[] 的视图。 */
            std::optional<json::ValueView> tus;
            /** @brief 模块感知预扫的结论。 */
            bool module_aware = false;
        };

        auto ComposeProject::load(
            const eval::EvalProjectOut&   project,
            const std::vector<ProjectCl>& project_cls,
            const DiarySink&              sink) -> bool
        {
            if (!project.error.empty())
            {
                sink.note(
                    std::format(
                        "compose: project {} skipped (eval error: {})",
                        project.name,
                        project.error.substr(
                            0,
                            std::min<std::size_t>(project.error.size(), 160))));
                return false;
            }
            if (!project.build_in_solution)
            {
                sink.note(
                    std::format(
                        "compose: project {} skipped (Build.0 not set for this "
                        "configuration)",
                        project.name));
                return false;
            }
            pcl = find_project_cl(project_cls, project.name);
            if (pcl == nullptr || pcl->cl.empty())
            {
                sink.note(
                    std::format(
                        "compose: project {} skipped (no cl resolved)",
                        project.name));
                return false;
            }

            // raw_json 二次解析：eval 的结构化面只提炼 5 字段，组装需要
            // 全部 37 项 + top_props（IntDir / MSBuildProjectDirectory）。
            try
            {
                parsed.emplace(json::Document::parse(project.raw_json));
            }
            catch (const std::exception& ex)
            {
                sink.note(
                    std::format(
                        "compose: project {} skipped (bad raw json: {})",
                        project.name,
                        ex.what()));
                return false;
            }
            const json::ValueView root = parsed->root();
            item_definition = root.get("cl_item_definition");
            const auto top_props = root.get("top_props");
            project_dir =
                top_props ? obj_str(*top_props, "MSBuildProjectDirectory") : "";
            int_dir = top_props ? obj_str(*top_props, "IntDir") : "";
            tus = root.get("tus");
            if (!item_definition || !tus || !tus->is_array()
                || project_dir.empty())
            {
                sink.note(
                    std::format(
                        "compose: project {} skipped (payload missing fields)",
                        project.name));
                return false;
            }

            // 模块感知预扫：工程内任一 TU 是模块单元（显式 CompileAs
            // 模块或模块扩展名命中）即感知——/ifcOutput 的发出条件
            // （记录通道实证：纯普通工程不发、感知工程每 TU 都发）。
            module_aware = scan_module_aware();
            return true;
        }

        auto ComposeProject::scan_module_aware() const -> bool
        {
            for (std::size_t i = 0; i < tus->size(); ++i)
            {
                const auto t = tus->at(i);
                if (!t || !t->is_object())
                {
                    continue;
                }
                const TuValues    values{*item_definition, *t};
                const std::string compile_as =
                    values.value({"compile_as", "CompileAs"});
                if (cg::util::ascii_iequals(compile_as, "CompileAsCppModule"))
                {
                    return true;
                }
                if (compile_as.empty()
                    || cg::util::ascii_iequals(compile_as, "Default"))
                {
                    const std::string ext = lower_ext_of(
                        [&]() -> std::string
                        {
                            const std::string abs = obj_str(*t, "abs");
                            return !abs.empty() ? abs : obj_str(*t, "file");
                        }());
                    if (ext == ".ixx" || ext == ".cppm")
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        /**
         * @brief 单个 TU 的组装：回放终值视图、源文件与接口单元位，按
         *        CL task 的开关次序把元数据合成进一条 ClInvocation。
         *
         * @internal 回放终值视图持有指向本对象成员 tu 的引用，本类不可
         *           拷贝、只能就地构造，并且只对 tus[] 里是对象的条目
         *           构造；所属工程的载荷以引用持有，itemdef 基线、cl
         *           路径、工程目录、中间目录与模块感知位都从它读。
         */
        class ComposeTu
        {
        public:
            /**
             * @brief 绑定所属工程的载荷与本 TU 的条目视图，建回放终值
             *        视图。
             *
             * @param project_in 所属工程（已装载）。
             * @param tu_in      tus[] 里本 TU 的条目（对象视图）。
             * @param sink_in    披露日记的写口。
             */
            ComposeTu(
                const ComposeProject&  project_in,
                const json::ValueView& tu_in,
                const DiarySink&       sink_in);

            ComposeTu(const ComposeTu&) = delete;
            auto operator=(const ComposeTu&) -> ComposeTu& = delete;

            /**
             * @brief 过滤并提炼本 TU：文件与绝对路径都空的、被
             *        ExcludedFromBuild 排除的跳过（排除的披露一行），其余
             *        定下源文件与接口单元位。
             *
             * @return 本 TU 是否参与组装。
             */
            [[nodiscard]]
            auto load() -> bool;

            /**
             * @brief 起一条调用：定下工作目录、真实 cl、INCLUDE 与参数
             *        向量的首项（cl 路径）。
             */
            void open(const std::string& include_env);

            /**
             * @brief 发出模块前置、include、调试信息、警告级、警告即错误、
             *        多处理器编译、内建函数、defines 与 undefines、字符串
             *        池化、最小重建、异常模型、运行库、函数级链接、禁用
             *        语言扩展、wchar_t 内建、运行时类型信息各族开关。
             */
            void emit_leading_switches();

            /**
             * @brief 发出语言标准、一致模式、预编译头与产物各族开关（模块
             *        产物、对象产物、PDB 产物）。
             */
            void emit_standard_switches();

            /**
             * @brief 发出浏览信息、外部警告级、调用约定、语言模式、禁用警告、
             *        强制包含、AdditionalOptions 各族开关，随后垫上接口单元
             *        的 /TP 与位置源文件收尾。
             */
            void emit_trailing_switches();

            /** @brief 所属工程的载荷。 */
            const ComposeProject& project_;
            /** @brief 本 TU 在 tus[] 里的条目视图。 */
            std::optional<json::ValueView> tu;
            /** @brief 披露日记的写口。 */
            DiarySink sink;
            /** @brief itemdef 基线加本 TU diff 的回放终值视图。 */
            TuValues values;
            /** @brief 源文件（绝对路径优先，缺省回条目里的文件路径）。 */
            std::string source;
            /** @brief 是否接口单元。 */
            bool interface_tu = false;
            /** @brief 合成出的调用。 */
            ClInvocation inv;

        private:
            /** @brief 本 TU 是否接口单元（显式模块位或模块扩展名）。 */
            [[nodiscard]]
            auto is_interface_tu() const -> bool;
        };

        ComposeTu::ComposeTu(
            const ComposeProject&  project_in,
            const json::ValueView& tu_in,
            const DiarySink&       sink_in)
            : project_{project_in}, tu{tu_in}, sink{sink_in},
              values{*project_in.item_definition, *tu}
        {
        }

        auto ComposeTu::load() -> bool
        {
            const std::string tu_file = obj_str(*tu, "file");
            const std::string tu_abs = obj_str(*tu, "abs");
            if (tu_file.empty() && tu_abs.empty())
            {
                return false;
            }
            const std::string excluded = obj_str(*tu, "excluded_from_build");
            if (!excluded.empty()
                && !cg::util::ascii_iequals(excluded, "false"))
            {
                sink.note(
                    std::format(
                        "compose: {} skipped (ExcludedFromBuild={})",
                        tu_file,
                        excluded));
                return false;
            }

            source = !tu_abs.empty() ? tu_abs : tu_file;
            interface_tu = is_interface_tu();
            return true;
        }

        auto ComposeTu::is_interface_tu() const -> bool
        {
            const std::string compile_as =
                values.value({"compile_as", "CompileAs"});
            if (cg::util::ascii_iequals(compile_as, "CompileAsCppModule"))
            {
                return true;
            }
            if (compile_as.empty()
                || cg::util::ascii_iequals(compile_as, "Default"))
            {
                const std::string ext = lower_ext_of(source);
                return ext == ".ixx" || ext == ".cppm";
            }
            return false;
        }

        void ComposeTu::open(const std::string& include_env)
        {
            inv.cwd = project_.project_dir;
            inv.real_cl = project_.pcl->cl;
            inv.include_env = include_env;
            std::vector<std::string>& argv = inv.argv_utf8;
            argv.push_back(project_.pcl->cl);
        }

        void ComposeTu::emit_leading_switches()
        {
            std::vector<std::string>& argv = inv.argv_utf8;

            // —— 开关合成（序 = CL task SwitchOrder 实证归纳）——

            // 模块前置族（模块感知工程的常规趟也带：分写两 token）。
            for (const std::string& dir : split_list(
                     values.value({"bmi_dirs", "AdditionalBMIDirectories"})))
            {
                argv.emplace_back("/ifcSearchDir");
                argv.push_back(dir);
            }
            for (const std::string& dep : split_list(values.value(
                     {"module_dependencies", "AdditionalModuleDependencies"})))
            {
                argv.emplace_back("/reference");
                argv.push_back(dep);
            }
            if (is_true(
                    values.value({"translate_includes", "TranslateIncludes"})))
            {
                argv.emplace_back("/translateInclude");
            }

            // include 族（连写）。
            for (const std::string& dir : split_list(values.value(
                     {"include_dirs", "AdditionalIncludeDirectories"})))
            {
                argv.push_back("/I" + dir);
            }

            // 调试信息族。
            {
                const std::string v =
                    values.value({"debug_format", "DebugInformationFormat"});
                if (cg::util::ascii_iequals(v, "ProgramDatabase"))
                {
                    argv.emplace_back("/Zi");
                }
                else if (cg::util::ascii_iequals(v, "EditAndContinue"))
                {
                    argv.emplace_back("/ZI");
                }
                else if (cg::util::ascii_iequals(v, "OldStyle"))
                {
                    argv.emplace_back("/Z7");
                }
                else if (!v.empty())
                {
                    sink.note(
                        std::format(
                            "compose: field DebugInformationFormat '{}' "
                            "unmapped, skipped",
                            v));
                }
            }

            // 警告级族（空值回落一级警告的属性默认档）。
            {
                const std::string wl =
                    values.value({"warning_level", "WarningLevel"});
                const std::string sw = warning_switch(wl);
                if (!sw.empty())
                {
                    argv.push_back(sw);
                }
                else
                {
                    sink.note(
                        std::format(
                            "compose: field WarningLevel '{}' unmapped, "
                            "skipped",
                            wl));
                }
            }

            // 警告即错误族（否定形 /WX-）。
            emit_tri(
                argv,
                sink,
                "TreatWarningAsError",
                values.value({"treat_warnings_errors", "TreatWarningAsError"}),
                "/WX",
                "/WX-",
                tri_of(values.value(
                    {"treat_warnings_errors", "TreatWarningAsError"})));

            // 多处理器编译（无否定形拼写，false/空都不发）。
            if (is_true(
                    values.value({"multiproc", "MultiProcessorCompilation"})))
            {
                argv.emplace_back("/MP");
            }

            // 内建函数（true → /Oi；无否定形——false/空都不发）。
            if (is_true(values.value({"intrinsics", "IntrinsicFunctions"})))
            {
                argv.emplace_back("/Oi");
            }

            // defines 族：CL task 唯一分写值开关族（"/D" "NAME"）。
            for (const std::string& name : split_list(
                     values.value({"defines", "PreprocessorDefinitions"})))
            {
                argv.emplace_back("/D");
                argv.push_back(name);
            }

            // undefines 族（连写）。
            for (const std::string& name : split_list(values.value(
                     {"undefines", "UndefinePreprocessorDefinitions"})))
            {
                argv.push_back("/U" + name);
            }

            // 字符串池化（否定形 /GF-）。
            emit_tri(
                argv,
                sink,
                "StringPooling",
                values.value({"string_pooling", "StringPooling"}),
                "/GF",
                "/GF-",
                tri_of(values.value({"string_pooling", "StringPooling"})));

            // 最小重建（否定形 /Gm-）。
            emit_tri(
                argv,
                sink,
                "MinimalRebuild",
                values.value({"minimal_rebuild", "MinimalRebuild"}),
                "/Gm",
                "/Gm-",
                tri_of(values.value({"minimal_rebuild", "MinimalRebuild"})));

            // 异常模型族。
            {
                const std::string v = values.value({"eh", "ExceptionHandling"});
                if (cg::util::ascii_iequals(v, "Sync"))
                {
                    argv.emplace_back("/EHsc");
                }
                else if (cg::util::ascii_iequals(v, "Async"))
                {
                    argv.emplace_back("/EHa");
                }
                else if (cg::util::ascii_iequals(v, "SyncCThrow"))
                {
                    argv.emplace_back("/EHcs");
                }
                else if (cg::util::ascii_iequals(v, "UnwindTables"))
                {
                    argv.emplace_back("/EHs-");
                }
                else if (!v.empty())
                {
                    sink.note(
                        std::format(
                            "compose: field ExceptionHandling '{}' unmapped, "
                            "skipped",
                            v));
                }
            }

            // 运行库族。
            {
                const std::string v =
                    values.value({"runtime_library", "RuntimeLibrary"});
                if (cg::util::ascii_iequals(v, "MultiThreaded"))
                {
                    argv.emplace_back("/MT");
                }
                else if (cg::util::ascii_iequals(v, "MultiThreadedDebug"))
                {
                    argv.emplace_back("/MTd");
                }
                else if (cg::util::ascii_iequals(v, "MultiThreadedDll"))
                {
                    argv.emplace_back("/MD");
                }
                else if (cg::util::ascii_iequals(v, "MultiThreadedDebugDll"))
                {
                    argv.emplace_back("/MDd");
                }
                else if (!v.empty())
                {
                    sink.note(
                        std::format(
                            "compose: field RuntimeLibrary '{}' unmapped, "
                            "skipped",
                            v));
                }
            }

            // 函数级链接（否定形 /Gy-）。
            emit_tri(
                argv,
                sink,
                "FunctionLevelLinking",
                values.value({"function_level", "FunctionLevelLinking"}),
                "/Gy",
                "/Gy-",
                tri_of(
                    values.value({"function_level", "FunctionLevelLinking"})));

            // 禁用语言扩展（true → 裸 /Za；无否定形，位置在
            // wchar_t 开关之前——记录通道实证）。
            if (is_true(values.value(
                    {"disable_lang_ext", "DisableLanguageExtensions"})))
            {
                argv.emplace_back("/Za");
            }

            // wchar_t 内建（否定形 /Zc:wchar_t-）。
            emit_tri(
                argv,
                sink,
                "TreatWChar_tAsBuiltInType",
                values.value(
                    {"treat_wchar_builtin", "TreatWChar_tAsBuiltInType"}),
                "/Zc:wchar_t",
                "/Zc:wchar_t-",
                tri_of(values.value(
                    {"treat_wchar_builtin", "TreatWChar_tAsBuiltInType"})));

            // 运行时类型信息（否定形 /GR-）。
            emit_tri(
                argv,
                sink,
                "RuntimeTypeInfo",
                values.value({"runtime_typeinfo", "RuntimeTypeInfo"}),
                "/GR",
                "/GR-",
                tri_of(values.value({"runtime_typeinfo", "RuntimeTypeInfo"})));
        }

        void ComposeTu::emit_standard_switches()
        {
            std::vector<std::string>& argv = inv.argv_utf8;

            // 语言标准（C++ 与 C 同位）。
            {
                const std::string cpp = cpp_std_switch(
                    values.value({"language_standard", "LanguageStandard"}));
                if (!cpp.empty())
                {
                    argv.push_back(cpp);
                }
                else if (
                    const std::string raw =
                        values.value({"language_standard", "LanguageStandard"});
                    !raw.empty() && !cg::util::ascii_iequals(raw, "Default"))
                {
                    sink.note(
                        std::format(
                            "compose: field LanguageStandard '{}' unmapped, "
                            "skipped",
                            raw));
                }
                const std::string c = c_std_switch(values.value(
                    {"language_standard_c", "LanguageStandard_C"}));
                if (!c.empty())
                {
                    argv.push_back(c);
                }
                else if (
                    const std::string raw = values.value(
                        {"language_standard_c", "LanguageStandard_C"});
                    !raw.empty() && !cg::util::ascii_iequals(raw, "Default"))
                {
                    sink.note(
                        std::format(
                            "compose: field LanguageStandard_C '{}' unmapped, "
                            "skipped",
                            raw));
                }
            }

            // 一致模式（false → /permissive；Default/空不发）。
            {
                const std::string v =
                    values.value({"conformance_mode", "ConformanceMode"});
                const Tri t = tri_of(v);
                if (t == Tri::True)
                {
                    argv.emplace_back("/permissive-");
                }
                else if (t == Tri::False)
                {
                    argv.emplace_back("/permissive");
                }
                else if (t == Tri::Unknown)
                {
                    sink.note(
                        std::format(
                            "compose: field ConformanceMode '{}' unmapped, "
                            "skipped",
                            v));
                }
            }

            // PCH 族：三态开关联动头名与产物文件。
            {
                const std::string use =
                    values.value({"pch_use", "PrecompiledHeader"});
                const std::string through =
                    values.value({"pch_through", "PrecompiledHeaderFile"});
                const std::string file =
                    values.value({"pch_file", "PrecompiledHeaderOutputFile"});
                if (cg::util::ascii_iequals(use, "Create"))
                {
                    argv.push_back("/Yc" + through);
                }
                else if (cg::util::ascii_iequals(use, "Use"))
                {
                    argv.push_back("/Yu" + through);
                }
                else if (
                    !use.empty() && !cg::util::ascii_iequals(use, "NotUsing"))
                {
                    sink.note(
                        std::format(
                            "compose: field PrecompiledHeader '{}' unmapped, "
                            "skipped",
                            use));
                }
                if (cg::util::ascii_iequals(use, "Create")
                    || cg::util::ascii_iequals(use, "Use"))
                {
                    argv.push_back("/Fp" + file);
                }
            }

            // 模块产物（分写；仅模块感知工程发——props 为全体工程布置
            // ModuleOutputFile 默认值（IntDir 形态），但记录通道实证
            // 纯普通工程不发该开关、含模块 TU 的工程每个 TU 都发；
            // 感知判据 = 工程内存在模块单元 TU。目录形态对接口单元
            // 拼 <全名>.ifc）。
            if (project_.module_aware)
            {
                const std::string v =
                    values.value({"module_output", "ModuleOutputFile"});
                if (!v.empty())
                {
                    argv.emplace_back("/ifcOutput");
                    if (is_dir_like(v) && interface_tu)
                    {
                        argv.push_back(v + file_name_of(source) + ".ifc");
                    }
                    else
                    {
                        argv.push_back(v);
                    }
                }
            }

            // 对象产物（连写；目录形态对接口单元拼 <全名>.obj）。
            {
                const std::string v =
                    values.value({"object_file", "ObjectFileName"});
                if (!v.empty())
                {
                    if (is_dir_like(v) && interface_tu)
                    {
                        argv.push_back(
                            "/Fo" + v + file_name_of(source) + ".obj");
                    }
                    else
                    {
                        argv.push_back("/Fo" + v);
                    }
                }
            }

            // PDB 产物（连写原样）。
            {
                const std::string v = values.value(
                    {"program_database", "ProgramDataBaseFileName"});
                if (!v.empty())
                {
                    argv.push_back("/Fd" + v);
                }
            }
        }

        void ComposeTu::emit_trailing_switches()
        {
            std::vector<std::string>& argv = inv.argv_utf8;

            // 浏览信息（true → /FR+IntDir；无否定形）。
            if (is_true(values.value({"browse_info", "BrowseInformation"})))
            {
                argv.push_back("/FR" + project_.int_dir);
            }

            // 外部警告级（继承档与一级警告的属性默认档都按记录实证承接）。
            {
                const std::string wl =
                    values.value({"warning_level", "WarningLevel"});
                const std::string v =
                    values.value({"external_warning", "ExternalWarningLevel"});
                if (cg::util::ascii_iequals(v, "Level0")
                    || cg::util::ascii_iequals(v, "Level1")
                    || cg::util::ascii_iequals(v, "Level2")
                    || cg::util::ascii_iequals(v, "Level3")
                    || cg::util::ascii_iequals(v, "Level4"))
                {
                    argv.push_back(
                        "/external:W" + std::to_string(warning_tier(v)));
                }
                else if (
                    v.empty()
                    || cg::util::ascii_iequals(v, "InheritWarningLevel"))
                {
                    // 空 = 属性默认档；Inherit = 主警告级同档
                    // （含空主警告级回落一级警告的同源默认）。
                    argv.push_back(
                        "/external:W" + std::to_string(warning_tier(wl)));
                }
                else if (!v.empty())
                {
                    sink.note(
                        std::format(
                            "compose: field ExternalWarningLevel '{}' "
                            "unmapped, skipped",
                            v));
                }
            }

            // 调用约定族。
            {
                const std::string v =
                    values.value({"calling_convention", "CallingConvention"});
                if (cg::util::ascii_iequals(v, "Cdecl"))
                {
                    argv.emplace_back("/Gd");
                }
                else if (cg::util::ascii_iequals(v, "FastCall"))
                {
                    argv.emplace_back("/Gr");
                }
                else if (cg::util::ascii_iequals(v, "StdCall"))
                {
                    argv.emplace_back("/Gz");
                }
                else if (cg::util::ascii_iequals(v, "VectorCall"))
                {
                    argv.emplace_back("/Gv");
                }
                else if (!v.empty())
                {
                    sink.note(
                        std::format(
                            "compose: field CallingConvention '{}' unmapped, "
                            "skipped",
                            v));
                }
            }

            // 语言模式：显式/默认扩展名推断；接口单元的 /TP 垫末尾
            // （FixupCLCompileOptions 的追加位——记录通道实证接口
            // 单元的 /TP 在全部 ToolSwitch 之后）。
            std::string trailing_tp;
            {
                const std::string v = values.value({"compile_as", "CompileAs"});
                const std::string ext = lower_ext_of(source);
                if (cg::util::ascii_iequals(v, "CompileAsC"))
                {
                    argv.emplace_back("/TC");
                }
                else if (cg::util::ascii_iequals(v, "CompileAsCpp"))
                {
                    argv.emplace_back("/TP");
                }
                else if (cg::util::ascii_iequals(v, "CompileAsCppModule"))
                {
                    argv.emplace_back("/interface");
                    trailing_tp = "/TP";
                }
                else if (v.empty() || cg::util::ascii_iequals(v, "Default"))
                {
                    if (ext == ".c")
                    {
                        argv.emplace_back("/TC");
                    }
                    else if (interface_tu)
                    {
                        argv.emplace_back("/interface");
                        trailing_tp = "/TP";
                    }
                    else
                    {
                        argv.emplace_back("/TP");
                    }
                }
                else
                {
                    sink.note(
                        std::format(
                            "compose: field CompileAs '{}' unmapped, skipped",
                            v));
                }
            }

            // 禁用警告族（连写，语言模式之后）。
            for (const std::string& w : split_list(values.value(
                     {"disable_warnings", "DisableSpecificWarnings"})))
            {
                argv.push_back("/wd" + w);
            }

            // 强制包含族（连写）。
            for (const std::string& f : split_list(
                     values.value({"forced_includes", "ForcedIncludeFiles"})))
            {
                argv.push_back("/FI" + f);
            }

            // AdditionalOptions：逐 token 垫在全部开关之后。
            for (const std::string& token : split_whitespace(
                     values.value({"additional_options", "AdditionalOptions"})))
            {
                argv.push_back(token);
            }

            if (!trailing_tp.empty())
            {
                argv.push_back(std::move(trailing_tp));
            }

            // 位置源文件收尾（求值通道天然绝对化）。
            argv.push_back(source);
        }

        /**
         * @brief 一次组装的循环层：披露日记的写口、INCLUDE 的取值与全部
         *        工程的调用清单，逐工程编排。
         */
        class ComposeRun
        {
        public:
            /**
             * @brief 绑定披露日记，定下 INCLUDE：组装选项的覆盖值优先，
             *        否则直读进程环境。
             */
            ComposeRun(const ComposeOptions& options, ComposeDiary* diary);

            /** @brief 逐工程走一遍，调用清单按工程次序、TU 次序收进
             *  out。 */
            void compose(
                const std::vector<eval::EvalProjectOut>& projects,
                const std::vector<ProjectCl>&            project_cls);

            /**
             * @brief 一个工程的整轮：装载与模块感知预扫、逐个 TU 合成，
             *        收尾披露已知不进命令行的字段。
             *
             * @internal 装载不通过的工程已在装载里披露，这里直接返回。
             *           tus[] 里不是对象的条目没有可组装的载荷，直接
             *           跳过。
             */
            void compose_project(
                const eval::EvalProjectOut&   project,
                const std::vector<ProjectCl>& project_cls);

            /** @brief 披露日记的写口（可空 = 不收集）。 */
            DiarySink sink;
            /** @brief 全体调用共享的 INCLUDE（';' 列表原文）。 */
            std::string include_env;
            /** @brief 全部工程的调用清单。 */
            std::vector<ClInvocation> out;
        };

        ComposeRun::ComposeRun(
            const ComposeOptions& options,
            ComposeDiary*         diary)
            : sink{diary}
        {
            // INCLUDE 直读一次、全体共享（覆盖值供测试钉死）。
            include_env = options.include_env.has_value()
                              ? *options.include_env
                              : cg::util::cstd::get_env("INCLUDE").value_or("");
        }

        void ComposeRun::compose(
            const std::vector<eval::EvalProjectOut>& projects,
            const std::vector<ProjectCl>&            project_cls)
        {
            for (const eval::EvalProjectOut& project : projects)
            {
                compose_project(project, project_cls);
            }
        }

        void ComposeRun::compose_project(
            const eval::EvalProjectOut&   project,
            const std::vector<ProjectCl>& project_cls)
        {
            ComposeProject payload;
            if (!payload.load(project, project_cls, sink))
            {
                return;
            }

            for (std::size_t i = 0; i < payload.tus->size(); ++i)
            {
                const auto tu = payload.tus->at(i);
                if (!tu || !tu->is_object())
                {
                    continue;
                }

                ComposeTu composer{payload, *tu, sink};
                if (!composer.load())
                {
                    continue;
                }
                composer.open(include_env);
                composer.emit_leading_switches();
                composer.emit_standard_switches();
                composer.emit_trailing_switches();
                out.push_back(std::move(composer.inv));
            }

            // 已知不进常规趟命令行的字段（记录通道实证，工程级披露）。
            note_known_unemitted(*payload.item_definition, sink);
        }

    } // namespace detail

} // namespace cg::msbuild::compose
