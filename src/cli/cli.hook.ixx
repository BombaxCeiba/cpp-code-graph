/**
 * @module cg.cli.hook
 *
 * @brief `ccg hook` 家族：Claude Code 集成管理加上随附蹦床脚本转发的
 *        四个处理器动作，再加启动器派生的工作进程动作。
 *
 * @internal 本模块只是外壳：自己不声明任何东西，再导出家族的全部子单元，
 *           名字仍都在 cg::cli::detail 下。子单元从下到上大致三层：
 *           底层是互不依赖的工具件（settings、text、childproc、inject），
 *           中层是查询与分析件（edit、brief、symbol、digest、locate、impact、
 *           changes、inject.facts、refs），上层是处理器与入口（posttool.fast、
 *           sessionstart、pretooluse、posttooluse、commands）；
 *           正则查询的启动器与工作进程协议在 cg.cli.hook.lookup。
 *
 * 三张面孔：
 * - `ccg hook install|uninstall|status --project|--user` 编辑
 *   settings.json 的 hooks 节。编辑器是保区间的 JSONC 重写器：被增删
 *   条目之外的每个字节都保持用户的原样（注释、排版、邻居条目），
 *   自有条目按针识别，uninstall 默认干跑并修剪清空的容器，无法解析
 *   的设置文件被拒绝、绝不覆写。
 * - `ccg hook posttooluse` / `ccg hook pretooluse` /
 *   `ccg hook sessionstart` / `ccg hook userpromptsubmit` 从 stdin 读一份
 *   Claude Code 钩子事件 JSON，以文档化的
 *   {hookSpecificOutput:{hookEventName, additionalContext}} 形状应答于
 *   stdout——其余一切静默，退出恒 0（钩子绝不可使它观察的工具调用
 *   失败）。重活经派生的 ccg 子进程运行（update + changes / stats），
 *   使机器 JSON 从管道到达而不与本进程自身的 stdout 契约混淆
 *   （std::print 绕过任何 cout rdbuf 交换）。
 * - `ccg hook lookupworker <键>` 是启动器派生的工作进程动作：读票、
 *   算文本、写记录或删票；协议在 cg.cli.hook.lookup。这是内部动作，
 *   不登记进规格表、不写进使用说明。
 */
export module cg.cli.hook;

export import cg.cli.hook.settings;
export import cg.cli.hook.text;
export import cg.cli.hook.childproc;
export import cg.cli.hook.inject;
export import cg.cli.hook.edit;
export import cg.cli.hook.brief;
export import cg.cli.hook.symbol;
export import cg.cli.hook.digest;
export import cg.cli.hook.locate;
export import cg.cli.hook.impact;
export import cg.cli.hook.changes;
export import cg.cli.hook.inject.facts;
export import cg.cli.hook.refs;
export import cg.cli.hook.posttool.fast;
export import cg.cli.hook.sessionstart;
export import cg.cli.hook.pretooluse;
export import cg.cli.hook.posttooluse;
export import cg.cli.hook.commands;
