// 平台名单同名函数的项目内形态：fake::EnumWindows 在项目内声明并定义，函数
// 体真的调用形参，调用方把 lambda 交给它。名字与平台名单里的接口相同，但声明
// 在项目根之内，不是平台接口：调用点的被调解析成这个函数，回调边只带被调用
// 位。同一份文件里对界外声明（sys/platform_api.h，项目根之外）的
// SetUnhandledExceptionFilter 与不带限定的 EnumWindows 的调用照旧是平台接口：
// 被调不解析，回调边带平台位。
#include <platform_api.h>

namespace fake
{

    int EnumWindows(long (*cb)(void*), long)
    {
        return static_cast<int>(cb(nullptr));
    }

} // namespace fake

static int  enum_fn(void*, long) { return 1; }
static long on_crash(void*) { return 0; }
static void unused_cb(int) {}

void install_lambda()
{
    fake::EnumWindows([](void*) { return 0L; }, 0);
}
void install_platform() { SetUnhandledExceptionFilter(&on_crash); }
// 不带限定的 EnumWindows 落到界外声明：与项目内的 fake::EnumWindows 并存时
// 仍按平台接口处理，不被按名字解析到项目内的同名函数。
void install_outside() { EnumWindows(enum_fn, 0); }
// 同一行上一个平台接口调用与一个项目内同名函数调用交付同一个目标：两个来源
// 位按位或落在同一条边上。
// clang-format off
void mixed_install() { SetUnhandledExceptionFilter(on_crash); fake::EnumWindows(on_crash, 0); }
// clang-format on
void not_listed_caller() { NotInList(&unused_cb); }
