// 平台回调 API 的声明，模拟系统头：本文件放在各回调夹具的项目根之外，被调
// 函数的声明因此算界外；名字在平台名单里且声明在界外的调用点才是平台接口
// （被调不解析成库内符号、回调边带平台位）。callback_platform_shadow 与
// callback_reg 两个夹具共用这一份声明。
#pragma once

extern "C"
{
    void     _beginthread(void (*)(void*), unsigned, void*);
    unsigned _beginthreadex(
        void*,
        unsigned,
        unsigned (*)(void*),
        void*,
        unsigned,
        unsigned*);
    unsigned long CreateThread(
        void*,
        unsigned,
        unsigned (*)(void*),
        void*,
        unsigned,
        unsigned*);
    void qsort(
        void*,
        unsigned long,
        unsigned long,
        int (*)(const void*, const void*));
    int EnumWindows(int (*)(void*, long), long);
    int
    SetWindowsHookExW(int, int (*)(int, unsigned, long), void*, unsigned long);
    int
    SetWindowsHookExA(int, int (*)(int, unsigned, long), void*, unsigned long);
    int SetUnhandledExceptionFilter(long (*)(void*));
    int NotInList(void (*)(int)); // 反例：名单外，无线索边
}
