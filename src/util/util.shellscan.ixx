/**
 * @module cg.util.shellscan
 *
 * @brief shell 命令的"字符串查找意图"提取层（PreToolUse 四工具监听）：
 *        Bash 命令经 tree-sitter 官方 Bash 语法
 *        解析后识别其中的 rg 调用并产出结构化查找请求；PowerShell
 *        命令经进程内 C# 对象宿主（cg.util.cshost）产出同构请求；Search
 *        工具载荷按候选字段直读。三方共用本模块定义的请求结构。
 *
 * 纪律硬线（宁漏勿猜）：任何动态成分（$ 展开、命令替换、变量引用）、
 * 未知旗标、反选语义、控制字符、超长模式一律放弃并携带原因；解析层
 * 是纯内存操作，除 PowerShell 桥接经引擎宿主外零输入输出。
 *
 * @internal
 * Bash 侧按 tree-sitter 路线：词法/
 * 切分/识别三层由语法树天然承担（heredoc 正文不构成 command 节点、
 * 注释内引号天然免疫、残缺输入产 ERROR 节点），rg 的旗标表解析与
 * 宁漏勿猜判定仍自守（用例矩阵 62 条的口径）。PowerShell 侧只做
 * 协议解析（shim 产 JSON），引擎路由与降级链全部在 cg.util.cshost。
 *
 * 子模块分工——cg.util.shellscan.model（查找引擎来源、路径提示形态、单条请求与一
 * 次提取的产出四个类型）、cg.util.shellscan.rg（rg 的旗标词表、查表助手与参数解
 * 析）、cg.util.shellscan.powershell（PowerShell 命令的垫片协议解析与 Search 载
 * 荷直读）、cg.util.shellscan.bash（Bash 命令的预筛、tree-sitter 遍历、反调
 * PowerShell 的桥接与提取主流程）。本模块只再导出 model、powershell、bash 三个
 * 单元：对导入方可见的名字不变；rg 由 bash 普通导入、不再导出。
 */
export module cg.util.shellscan;

export import cg.util.shellscan.model;
export import cg.util.shellscan.powershell;
export import cg.util.shellscan.bash;
