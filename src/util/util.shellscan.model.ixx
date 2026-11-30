/**
 * @module cg.util.shellscan.model
 *
 * @brief 请求模型：查找引擎来源、路径提示形态、单条结构化查找请求与一次提取的产
 *        出。纯类型，不含解析逻辑。
 */
export module cg.util.shellscan.model;

import std;

export namespace cg::util::shellscan
{

    /** @brief 查找引擎来源（请求溯源，供诊断与日志）。 */
    enum class Engine : std::uint8_t
    {
        Rg,           ///< Bash 命令中的 ripgrep 调用
        SelectString, ///< PowerShell 的 Select-String / sls 调用
        SearchField,  ///< Search 工具载荷的字段直读
    };

    /** @brief 路径提示形态：无 / 读上游管道（路径语义化为 stdin）/ cd 之后。 */
    enum class PathKind : std::uint8_t
    {
        None,
        StdinPipe,
        AfterCd,
    };

    /**
     * @brief 单条结构化查找请求（结构化查找请求的 C++ 形态）。
     *
     * patterns 允许多值（rg -e a -e b、-Pattern a,b）；single 标记引擎侧
     * 的"恰好一个查找意图"（提取层按 pattern 数量派生）。下游归一化闸门
     * 对非 fixed 的多 pattern 请求按交替分支同款护栏消费（OR 语义与顶层
     * 交替同构的"多词并查"）；引擎显式写 single=false 的单 pattern 请求
     * 仍按多意图拒——那是引擎对意图数的显式否决，不是数量派生产物。
     */
    struct ShellRequest
    {
        Engine                   engine = Engine::Rg;
        std::vector<std::string> patterns;
        bool                     single = true;
        bool fixed = false; ///< rg -F / Select-String -SimpleMatch
        std::vector<std::string> paths;
        std::vector<std::string> globs; ///< 仅 rg -g 收集，下游暂不消费
        std::vector<std::string> types; ///< 仅 rg -t 收集，下游暂不消费
        PathKind                 path_kind = PathKind::None;
        std::string              cwd_hint; ///< 仅 AfterCd 且 cd 目标静态时有值
    };

    /** @brief 一次提取的完整产出：请求列表加至多一个整体放弃原因。 */
    struct ShellExtractOutcome
    {
        std::vector<ShellRequest> requests;
        std::string               skip; ///< 首个识别为查找但被硬线拒绝的原因
        std::string skip_all;           ///< 整串放弃原因（伪 rg/别名遮蔽语境）
    };

} // namespace cg::util::shellscan
