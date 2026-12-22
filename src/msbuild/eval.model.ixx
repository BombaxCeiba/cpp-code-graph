/**
 * @module cg.msbuild.eval.model
 *
 * @brief 求值请求与事件产物。发现逻辑和 Windows 会话共用这些类型，
 *        会话本身不依赖发现逻辑或刷新快照。
 */
export module cg.msbuild.eval.model;

import std;

export namespace cg::msbuild::eval
{

    /** @brief Begin 请求里的成员工程（ccg 侧 sln 解析的强类型产物）。 */
    struct EvalProjectIn
    {
        std::string name;    ///< sln 条目名
        std::string vcxproj; ///< 绝对 .vcxproj（正斜杠）
        std::string guid;    ///< "{...}"（sln 原样，含花括号）
        std::string cfg;     ///< 成员 ActiveCfg 的配置段（"Debug"）
        std::string plat;    ///< 成员 ActiveCfg 的平台段（"x64"）
        bool build = true;   ///< Build.0 参与位（披露字段；组装侧过滤依据）
    };

    /**
     * @brief 一次求值会话的完整请求（Begin 载荷的强类型面 + ObjCreate
     *        构造参数）。
     */
    struct EvalRequest
    {
        std::string solution;     ///< sln 绝对路径
        std::string config;       ///< 解决方案配置（"Debug"）
        std::string platform;     ///< 解决方案平台（"x64"）
        std::string vs_root;      ///< VS 安装根（VsInstallRoot 注入值）
        std::string vc_targets;   ///< VCTargetsPath（尾反斜杠）
        std::string vs_version;   ///< VisualStudioVersion（"18.0"）
        std::string assembly_dir; ///< MSBuild.exe 同目录（ObjCreate 构造参数）
        std::vector<EvalProjectIn> projects; ///< 成员清单（ActiveCfg 非空者）
    };

    /** @brief 单 TU 的枚举产物（37 字段完整面留在工程级 raw_json）。 */
    struct EvalTu
    {
        std::string file;                ///< EvaluatedInclude 原样
        std::string abs;                 ///< 绝对化（工程目录合成）
        std::string excluded_from_build; ///< 非空且非 "false" 时的原样值
    };

    /**
     * @brief 单工程求值产物（project 事件的结构化面 + 原始 JSON 全文）。
     */
    struct EvalProjectOut
    {
        std::string name;
        std::string guid;
        std::string vcxproj;
        std::string active_cfg;
        std::string active_platform;
        bool        build_in_solution = true;
        bool        degraded_missing_imports = false;
        std::string error; ///< 空 = 成功；非空 = 工程级失败（不中断会话）
        // —— 断言与披露用的关键字段提炼（完整 37 字段面在 raw_json）——
        std::string platform_toolset; ///< top_props 的 PlatformToolset
        std::string
            language_standard; ///< cl_item_definition 的 LanguageStandard
        std::string
            defines; ///< cl_item_definition 的 PreprocessorDefinitions 原样
        std::size_t         tu_count = 0;
        std::vector<EvalTu> tus;
        /** @brief 已解析 import 闭包的绝对路径（降级腿未解析的条目是
         *         "?"——快照构建侧跳过该占位）。 */
        std::vector<std::string> import_closure;
        std::string raw_json; ///< project 事件 JSON 全文（组装器与取证面）
    };

    /**
     * @brief 一轮求值会话的终态。
     *
     * completed 为真（拉到 summary）时 ok/failed_projects 是 summary 计数，
     * projects 含每个成员的结构化产物（失败工程带 error 字段，不中断）。
     * completed 为假 = 通道级失败（通道失败形态：线不可用 / 通道错误码 / 看门狗
     * 超时 / 坏事件行），error 携带诊断文本，timed_out 单独标记看门狗
     * 放弃等待（会话已 abandon，不再拆除）。
     */
    struct EvalOutcome
    {
        bool                        completed = false;
        bool                        timed_out = false;
        std::size_t                 ok_projects = 0;
        std::size_t                 failed_projects = 0;
        std::vector<EvalProjectOut> projects;
        std::string                 error;
        std::size_t tu_field_checks = 0; ///< summary 自检：回放校验次数
        std::size_t mismatches = 0;      ///< summary 自检：失配次数（须为 0）
    };

} // namespace cg::msbuild::eval
