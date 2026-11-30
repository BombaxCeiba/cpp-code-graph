/**
 * @module cg.msbuild.compose.model
 *
 * @brief 组装器的数据模型：字段面登记表、披露日记与组装选项。
 *
 * @internal 取值与开关映射（cg.msbuild.compose.fields）和三层合成流程
 *           （cg.msbuild.compose.invocations）都要用到这几个类型，而
 *           定义入口函数的 cg.msbuild.compose 又要导入那两个单元；模块
 *           之间不能互相导入，所以数据模型单独成最底层的单元，由
 *           cg.msbuild.compose 再导出。
 */
export module cg.msbuild.compose.model;

import std;

export namespace cg::msbuild::compose
{

    /**
     * @brief TU 元数据字段面的一行登记（diff 存储短名 ↔ MSBuild 名）。
     */
    struct TuField
    {
        std::string_view tu_key;  ///< tus[] 的 diff 键（垫片侧 FieldNames）
        std::string_view msb_key; ///< cl_item_definition 键（MsbuildNames）
    };

    /**
     * @brief 组装器消费的字段面全集（37 项元数据；ExcludedFromBuild 是
     *        过滤位不走映射，合计 38 面口径）。
     *
     * @internal 与垫片侧 MsbuildEval.cs 的 FieldNames/MsbuildNames 平行
     * 数组同源——跨语言无法共享单一常量，本表是该字段面在 C++ 侧的
     * 登记同步点；回放测试钉死键集快照，任何一侧漂移先红单测。
     */
    inline constexpr TuField tu_fields[] = {
        {"defines", "PreprocessorDefinitions"},
        {"undefines", "UndefinePreprocessorDefinitions"},
        {"include_dirs", "AdditionalIncludeDirectories"},
        {"external_include", "ExternalIncludePath"},
        {"forced_includes", "ForcedIncludeFiles"},
        {"additional_options", "AdditionalOptions"},
        {"language_standard", "LanguageStandard"},
        {"language_standard_c", "LanguageStandard_C"},
        {"pch_use", "PrecompiledHeader"},
        {"pch_through", "PrecompiledHeaderFile"},
        {"pch_file", "PrecompiledHeaderOutputFile"},
        {"compile_as", "CompileAs"},
        {"conformance_mode", "ConformanceMode"},
        {"runtime_library", "RuntimeLibrary"},
        {"warning_level", "WarningLevel"},
        {"external_warning", "ExternalWarningLevel"},
        {"disable_warnings", "DisableSpecificWarnings"},
        {"treat_warnings_errors", "TreatWarningAsError"},
        {"multiproc", "MultiProcessorCompilation"},
        {"debug_format", "DebugInformationFormat"},
        {"eh", "ExceptionHandling"},
        {"function_level", "FunctionLevelLinking"},
        {"intrinsics", "IntrinsicFunctions"},
        {"string_pooling", "StringPooling"},
        {"minimal_rebuild", "MinimalRebuild"},
        {"browse_info", "BrowseInformation"},
        {"treat_wchar_builtin", "TreatWChar_tAsBuiltInType"},
        {"runtime_typeinfo", "RuntimeTypeInfo"},
        {"disable_lang_ext", "DisableLanguageExtensions"},
        {"calling_convention", "CallingConvention"},
        {"scan_modules", "ScanSourceForModuleDependencies"},
        {"translate_includes", "TranslateIncludes"},
        {"module_dependencies", "AdditionalModuleDependencies"},
        {"bmi_dirs", "AdditionalBMIDirectories"},
        {"module_output", "ModuleOutputFile"},
        {"object_file", "ObjectFileName"},
        {"program_database", "ProgramDataBaseFileName"},
    };

    /**
     * @brief 组装过程的披露日记（verbose 面）。
     *
     * 行语义三类：跳过（工程级参与位 / TU 级排除 / 坏载荷）、不代言
     * （未映射字段、未知枚举值——"compose: field X unmapped, skipped"
     * 形态）、已知不进命令行的字段说明（ExternalIncludePath 与
     * ScanSourceForModuleDependencies——记录通道实证 CL task 不为它们
     * 发常规趟开关，求值通道同形）。
     */
    struct ComposeDiary
    {
        std::vector<std::string> notes; ///< 逐条披露行（人读，非协议面）
    };

    /**
     * @brief 组装选项。
     */
    struct ComposeOptions
    {
        /**
         * @brief INCLUDE 环境覆盖（';' 列表原文）。
         *
         * @internal 缺省（nullopt）时直读进程 INCLUDE 一次、全体 invocation
         * 共享——记录通道 wrap 捕获的 INCLUDE 同样源自 ccg 进程环境
         * （MSBuild 子进程原样继承），两通道同源故直读即同值；测试用
         * 覆盖值钉死断言面（不受宿主环境影响）。
         */
        std::optional<std::string> include_env;
    };

} // namespace cg::msbuild::compose
