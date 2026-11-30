/**
 * @module cg.util.platform
 *
 * @brief 平台守卫下的运行时探针集。
 *
 * @internal
 * 直接调用系统接口并取用、释放资源的只有封装单元：本模块家族的各子模块与句柄、
 * 宿主桥接、崩溃转储、引擎装载等单元；另有少数单元为了不涉及资源的系统调用（取
 * 当前目录、读环境变量、探测文件属性一类）而包含平台头。本模块家族的每个助手都
 * 有 Windows 与 POSIX 两个分支（跨平台规则要求两分支皆实现）；宏与 C 声明永不跨
 * 模块边界，所以平台头住在各子模块的全局模块片段里。家族各子模块取到的句柄与文
 * 件描述符一律立即交给 cg.util.handle 的拥有型对象，关闭调用只出现在拥有者那
 * 里；必须提前关闭的用显式复位。
 *
 * 函数按职责分域在点分子模块实现：cg.util.platform.process（进程探针）、
 * cg.util.platform.file（文件系统操作）、cg.util.platform.environment（进程环境
 * 与文本转换）、cg.util.platform.exec（子进程捕获）、cg.util.platform.childrun
 * （仅 Windows 的配置化捕获原语）、cg.util.platform.cpu（处理器能力探测）。本单
 * 元聚合再导出，消费者经 import cg.util.platform 取得全部名字，可达面不变。
 */
export module cg.util.platform;

export import cg.util.platform.process;
export import cg.util.platform.environment;
export import cg.util.platform.cpu;
export import cg.util.platform.file;
export import cg.util.platform.exec;
export import cg.util.platform.childrun;
