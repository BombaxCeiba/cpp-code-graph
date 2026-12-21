// 平台回调 API 名单夹具（取五种形态）：接口声明来自项目根之外的
// ../callback_platform_shadow/sys/platform_api.h（模拟系统头），调用点的被调
// 声明在界外，名字在平台名单里即按平台接口处理（externalout 夹具同哲学）。
#include <platform_api.h>

static int      cmp(const void* a, const void* b) { return 0; }
static unsigned thread_fn(void*) { return 0; }
static void     begin_fn(void*) {}
static int      enum_fn(void*, long) { return 1; }
static int      hook_fn(int, unsigned, long) { return 0; }
static int      hook_a_fn(int, unsigned, long) { return 0; }
static long     unhandled_fn(void*) { return 0; }
static void     unused_cb(int) {}

void install()
{
    _beginthread(&begin_fn, 0, nullptr);                        // 位1 取址
    _beginthreadex(nullptr, 0, thread_fn, nullptr, 0, nullptr); // 位3 隐式
    CreateThread(nullptr, 0, thread_fn, nullptr, 0, nullptr);   // 位3 隐式
    qsort(nullptr, 0, 0, cmp);                   // 位4 函数名隐式
    EnumWindows(enum_fn, 0);                     // 位1 隐式
    SetWindowsHookExW(0, hook_fn, nullptr, 0);   // 位2 隐式
    SetWindowsHookExA(0, hook_a_fn, nullptr, 0); // 位2 隐式
    SetUnhandledExceptionFilter(unhandled_fn);   // 位1 隐式
    NotInList(unused_cb);                        // 反例
}
