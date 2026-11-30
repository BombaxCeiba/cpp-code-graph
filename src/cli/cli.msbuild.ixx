/**
 * @module cg.cli.msbuild
 *
 * @brief `ccg msbuild` 提取运行器：准备、通道、运行三个子单元的聚合壳。
 *
 * @internal 子单元按职责分三件：`cg.cli.msbuild.setup`（输入与列表、配置清单、
 *           工作区路径与工具链发现）、`cg.cli.msbuild.channel`（求值与构建
 *           两条通道的产物、沙箱泄漏扫描）、`cg.cli.msbuild.run`（总入口、
 *           翻译落盘、索引尾、逐配置编排与注册表写回）。名字都留在
 *           `cg::cli::detail`。
 */
export module cg.cli.msbuild;

export import cg.cli.msbuild.setup;
export import cg.cli.msbuild.channel;
export import cg.cli.msbuild.run;
