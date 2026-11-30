/**
 * @module cg.clang.bmi
 *
 * @brief 按目标供应 std 模块源 + 引擎锁定的 BMI 自建缓存。
 *
 * 树没有编译数据库时，模块单元无法骑构建产出的 BMI——本模块让 ccg
 * 自己产出它们：按标准库实现发现 std 模块源（libc++ 经驱动器自身的
 * libc++.modules.json；libstdc++ 的 bits/std.cc 经驱动器或 g++；MSVC
 * STL 的 modules/std.ixx 经驱动器 include 列表自动探测到的工具集），
 * 按 (引擎, 配置, 工具集) 一次性构建 std + std.compat 到
 *   `<配置目录>`/bmi-self-`<platform>`/`<engine_key>`/（配置目录 =
 * `<文件夹>`/`<配置>`/）
 * （建目录时尽力请求 NTFS 压缩），用 clang-scan-deps 做模块单元的
 * P1689 扫描，以显式 -fmodule-file=`<dep>`=`<pcm>` 映射按拓扑序构建接口
 * BMI DAG（分区用 mod:part 拼写——绝不用 prebuilt 路径），并交给调用
 * 方合成编译命令，其解析投喂每个 import 的传递闭包（分区与整模块
 * 再导出都必须在每次消费编译被投喂）。
 *
 * 本模块只做重导出：数据模型、清单与产物校验、工具链与标准库源发现、
 * 命令行开关处理、模块依赖扫描、接口 BMI 的构建各在一个子单元里，
 * 自建流水线（self_build_modules）按路由、扫描、缓存、依赖图、合成
 * 五个阶段各占一个子单元，总编排与守卫、汇总在合成单元里。
 *
 * @internal
 * 正确性按构造键控：缓存身份 = 引擎版本 + 规范生产者 flag 向量 +
 * stdlib 源内容，绝无 clang 侧的陈旧校验；失效沿模块 DAG 向下级联
 * （引擎变更整目录作废、配置键变更新子树、接口源内容变更级联重建
 * 其全部下游、pcm 字节与 mtime 永不作有效性、std 源变更随配置键
 * 自动失效）。缓存目录内的 manifest.json 记
 * 录每个 pcm 的溯源，使后续运行复用未变接口、只重建编辑的下游、
 * 清除离开 DAG 的模块。
 */
export module cg.clang.bmi;

export import cg.clang.bmi.model;
export import cg.clang.bmi.manifest;
export import cg.clang.bmi.toolchain;
export import cg.clang.bmi.switches;
export import cg.clang.bmi.scan;
export import cg.clang.bmi.build;
export import cg.clang.bmi.route;
export import cg.clang.bmi.plan;
export import cg.clang.bmi.cache;
export import cg.clang.bmi.graph;
export import cg.clang.bmi.compose;
