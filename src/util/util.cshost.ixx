/**
 * @module cg.util.cshost
 *
 * @brief C# 对象宿主的进程内装载与对象桥（Select-String 引擎面与
 *        MSBuild 求值面共宿主）：加载前微秒级预筛只对命中命令付费；
 *        Select-String 面走四候选降级链（装机版 dotnet 直载 → 独立
 *        dotnet → 商店版复制【含时间戳自刷新】→ 5.1），求值面钉 51 线
 *        （mscoree + CLR 4.0）。
 *
 * 宿主接口（CLR 宿主与 hostfxr 的平台 API 与降级链路由）只出现在族内四个
 * Windows 单元里：cg.util.cshost.engine（引擎状态与类型声明）、
 * cg.util.cshost.hostfxr（候选计划探测）、cg.util.cshost.chain（装载与择线）、
 * cg.util.cshost.channel（通道与命令载荷）；工程其他任何地方不得接触这些宿主接
 * 口，族外单元不得导入它们，本模块也不再导出它们。对象协议：垫片侧两类
 * （SelectStringCore / MsbuildEval）各配静态工厂与句柄表，宿主经
 * ObjCreate/ObjCall/ObjDestroy 三件按句柄操作对象——51 线经命名共享
 * 内存（ExecuteInDefaultAppDomain 只接受单字符串参数），7 线经
 * [UnmanagedCallersOnly] 结构体桥（size + abi_version 双字段前缀，
 * 未来加字段时旧垫片按 size 判据直接暴露不匹配）。两线的垫片（构建期
 * 从同一份 C# 源码编译成 ccg-cshost51/7.dll，随可执行文件同目录分发
 * ——发布面经安装规则、开发树经构建期拷贝，装载唯一路线是同目录直载）
 * 持有互不可见的句柄表（各归各的 AppDomain / 默认 ALC）。
 *
 * 生命周期双侧联控（计数在 C++ 宿主侧、拆除动作在垫片侧）：句柄由
 * CsRef 以计数 1 接管，拷贝 = AddRef、析构 = Release，归零触发
 * ObjDestroy 的垫片拆除三件套（条目移除 → OnFinalRelease 钩子 →
 * GCHandle.Free）。垫片侧句柄 token 折入代次号，条目移除或槽复用后
 * 旧 token 永久失效（stale-handle 专用错误码），两侧对拆除的表决
 * 闭合；Release 归零后句柄已死，再对同号 AddRef 是错误用法（归零即
 * 失效纪律）。看门狗超时路径的会话走放弃分支（abandon）：只弃计数、
 * 不拆除——垫片孤儿线程仍在使用对象，此刻 GCHandle.Free 等于对托管
 * 对象的 use-after-free。
 *
 * 通道回传上限按句柄类分级：SelectStringCore 句柄沿用 64KB 视图
 * （行为零变化），MsbuildEval 句柄用 4MB 大视图（单工程事件量级）；
 * 垫片从视图容量自证档位。MsbuildEval 仅 51 线承载（VS 自带
 * Microsoft.Build.dll 是 net472 程序集，CoreCLR 装不下 .NET Framework
 * 家族），7 线的 ObjCreate 请求它返回"不被本线承载"专用错误码。
 *
 * @internal
 * Windows 专属单元的全局模块片段带 windows.h、objbase.h 与 winioctl.h 三件
 * （objbase 提供 IUnknown/GUID 与 interface 宏；winioctl 提供 reparse 点解
 * 析）；CLR 宿主最小 COM 接口集的方法序与 GUID 逐字取自 Windows SDK 的
 * metahost.h / mscoree.h，避免依赖 NETFXSDK 的存在性；hostfxr 的最小函数指针类
 * 型取自官方 hostfxr.h / coreclr_delegates.h 规格。POSIX 分支无平台头、全部入口
 * 返回不可用。任何降级链失败都走快速否决：返回不可用，绝不抛出、绝不崩溃。协议
 * 载荷的 JSON 构造经 cg.util.json 门面（自带库纪律，严禁手写序列化）。
 *
 * 资源持有的口径：宿主运行时交出来的东西——动态库句柄、hostfxr 运行时
 * 上下文、接口指针、命名共享内存的句柄与视图、结构体桥交回的结果串、
 * 文件句柄——一律由拥有型对象持有，释放调用只出现在拥有者的析构与
 * 删除器里，本模块家族各单元的普通函数里没有人手配对的取与放。按设计常驻到进程
 * 退出的资源（两条线各自装载的库、5.1 线的运行时宿主接口指针、7 线的三件委托）
 * 在装载成功时显式交出所有权，登记在进程级引擎状态里。对象协议的三个原语只导出
 * 给协议测试（protocol_test 命名空间），本模块家族内部与生产代码一律经引用计数
 * 句柄 CsRef。
 *
 * 子模块分工——cg.util.cshost.model（六个协议类型与两个字节判定函数）、
 * cg.util.cshost.protocol（引用计数句柄、开门函数、便捷入口、诊断入口与协议测试
 * 面）经本模块再导出，消费者经 import cg.util.cshost 取得全部公开名字，可达面不
 * 变。
 */
export module cg.util.cshost;

export import cg.util.cshost.model;
export import cg.util.cshost.protocol;
