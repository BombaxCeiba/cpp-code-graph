/**
 * @module cg.msbuild.compose
 *
 * @brief MSBuild 求值通道的组装器：把求值元数据（cg.msbuild.eval 的
 *        工程级 cl_item_definition 与 TU 级 diff 存储）合成为 cl 方言的
 *        ClInvocation 列表——求值通道的 argv 生产侧（记录通道的 wrap
 *        捕获是它的对照真值臂）。
 *
 * 产出 std::vector<cg::msbuild::ClInvocation>（translate.ixx 的唯一载荷
 * 契约），无缝进 adapt_cl 与 classify_cl_pch：翻译层（/X 与 -imsvc 物化、
 * 兼容版本三级回退、/Zc:twoPhase- 透明追加）与 PCH 分类、旁车、索引尾
 * 全部原样复用。
 *
 * 组装纪律（三条，缺一不可）：
 * 1. 只发 MSBuild 真会发的开关——每个字段的开关拼写、连写/分写形态、
 *    否定形、属性默认档都经记录通道实测（本机 VS 18/v145 工具集对
 *    仓内夹具的 wrap 捕获），未实证的字段值域按"不发明"处理：未映射
 *    字段与未知枚举值只披露、不转译；
 * 2. 逐 TU 单命令——求值通道没有 MSBuild 的批处理趟（一次 cl 调用带
 *    多个位置源文件），每个 ClCompile item 恰一条 invocation、单个
 *    位置源文件；
 * 3. 过滤先行——build_in_solution 为假的工程整体跳过（sln 的 Build.0
 *    参与位），item 级 ExcludedFromBuild 非假跳过；两道过滤之后剩下的
 *    才是"构建参与 TU 集"。
 *
 * @internal
 * 字段面 37 项元数据（diff 存储短名 ↔ MSBuild metadata 名的平行表）与
 * 垫片侧 MsbuildEval.cs 的 FieldNames/MsbuildNames 数组同源；跨语言无法
 * 共享单一常量，此表是该字段面的 C++ 登记同步点（回放测试钉死键集，
 * 任何一侧漂移先红单测）。开关合成序 = MSBuild CL task 的 SwitchOrder
 * 实证归纳：模块前置族（/ifcSearchDir /reference /translateInclude）
 * 居首，/I 族、/Zi 族、警告族、/D 族（分写两 token——CL task 唯一的
 * 分写值开关族）、运行库族、/std 族、PCH 族（/Yc /Yu 连写头名 + /Fp
 * 连写）、产物族（/ifcOutput 分写、/Fo /Fd 连写）、/external:W 族、
 * 调用约定族、/TP//TC、/wd 与 /FI 族，AdditionalOptions 逐 token 垫尾、
 * 位置源文件收尾。与记录通道的差异面（CL task 属性默认值族 /c /nologo
 * /diagnostics:column /JMC /sdl /GS /fp /Ox /RTC /FS /Zc:forScope
 * /Zc:inline /FC /errorReport 与扫描趟开关 /scanDependencies
 * /sourceDependencies——求值面不可见、纯求值无扫描趟）不在此层补造，
 * 由对照判据显式登记（测试的投影规则同源声明）。
 *
 * 单元分工：数据模型（TuField、tu_fields、ComposeDiary、ComposeOptions）
 * 在 cg.msbuild.compose.model，本单元再导出；字段面的取值与开关拼写
 * 映射在 cg.msbuild.compose.fields，三层合成流程（一次组装、单个工程、
 * 单个 TU 各一个拥有数据的类）在 cg.msbuild.compose.invocations——后两
 * 个是内部单元，都不经本单元导出。入口函数与模块开关拼写的静态断言
 * 留在本单元。
 */
export module cg.msbuild.compose;

import std;
import cg.util;
import cg.msbuild.pipeline;  // ProjectCl（逐工程 cl）
import cg.msbuild.translate; // ClInvocation（载荷契约）
import cg.msbuild.eval;      // EvalProjectOut（求值产物）
import cg.msbuild.compose.invocations;

export import cg.msbuild.compose.model;

export namespace cg::msbuild::compose
{

    /**
     * @brief 把求值工程产物组装成 ClInvocation 列表。
     *
     * 输入两侧：projects = 求值会话的工程终态（raw_json 携带 37 字段面），
     * project_cls = 逐工程 cl 解析结果（pipeline::resolve_project_cls 的
     * 产物，sln 条目名与求值成员名同源对齐；匹配不到 cl 的工程披露跳过
     * ——组装器不发明编译器路径）。
     *
     * 失败语义：不抛异常——坏 raw_json 的工程披露跳过（求值会话本身
     * 已完成，工程级 error 已在 EvalProjectOut.error 承载，CLI 分派层
     * 按部分成功语义披露计数）；本层永远产出"可组装面"的全部条目。
     *
     * @param projects    求值工程产物（含失败工程——error 非空者披露跳过）。
     * @param project_cls 逐工程 cl（resolve_project_cls 产物）。
     * @param options     include_env 覆盖等。
     * @param diary       披露日记出参（可空 = 不收集）。
     */
    [[nodiscard]]
    auto compose_invocations(
        const std::vector<eval::EvalProjectOut>& projects,
        const std::vector<ProjectCl>&            project_cls,
        const ComposeOptions&                    options = {},
        ComposeDiary* diary = nullptr) -> std::vector<ClInvocation>;

} // namespace cg::msbuild::compose

// ---------------------------------------------------------------------------
// 实现。
// ---------------------------------------------------------------------------
namespace cg::msbuild::compose
{

    namespace
    {

        /** 模块开关拼写的单点清单锚（第二生产侧消费协议：组装器合成
         *  的模块开关必须按 cg.util.msvcswitch 的规范拼写发出——静态
         *  断言钉死成员资格，清单改名或组装器漂移先红编译）。 */
        static_assert(
            std::ranges::find(cg::util::msvcswitch::valued, "ifcOutput")
            != std::end(cg::util::msvcswitch::valued));
        static_assert(
            std::ranges::find(cg::util::msvcswitch::valued, "ifcSearchDir")
            != std::end(cg::util::msvcswitch::valued));
        static_assert(
            std::ranges::find(cg::util::msvcswitch::valued, "reference")
            != std::end(cg::util::msvcswitch::valued));

    } // namespace

    auto compose_invocations(
        const std::vector<eval::EvalProjectOut>& projects,
        const std::vector<ProjectCl>&            project_cls,
        const ComposeOptions&                    options,
        ComposeDiary* diary) -> std::vector<ClInvocation>
    {
        detail::ComposeRun run{options, diary};
        run.compose(projects, project_cls);
        return std::move(run.out);
    }

} // namespace cg::msbuild::compose
