/**
 * @brief 名单里的名字在项目内只有前置声明：翻译单元自己前置声明 EnumWindows 与
 *        SetUnhandledExceptionFilter（函数体不在项目里），不是平台接口。项目内
 *        另有定义了函数体的同名函数：fake::EnumWindows（命名空间不同）与全局
 *        命名空间里签名不同的 EnumWindows（命名空间相同）。界内的名单名字只认
 *        精确解析：前置声明的两个调用点不解析成库内符号，不出回调边，不出交付
 *        事实；有定义的同名函数照常精确解析，回调边只带被调用位。
 */
extern "C"
{
    int EnumWindows(int (*)(void*, long), long);
    int SetUnhandledExceptionFilter(long (*)(void*));
}

namespace fake
{

    int EnumWindows(long (*cb)(void*), long)
    {
        return static_cast<int>(cb(nullptr));
    }

} // namespace fake

int EnumWindows(long (*cb)(void*), long)
{
    return static_cast<int>(cb(nullptr));
}

static int  enum_fn(void*, long) { return 1; }
static long on_crash(void*) { return 0; }

void install_lambda()
{
    fake::EnumWindows([](void*) { return 0L; }, 0);
}
void install_platform() { SetUnhandledExceptionFilter(&on_crash); }
void install_outside() { EnumWindows(enum_fn, 0); }
void install_same_ns()
{
    EnumWindows([](void*) { return 0L; }, 0);
}
