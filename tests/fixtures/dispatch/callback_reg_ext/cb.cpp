#include <cstdlib>
#include <functional>
#include <utility>

using Callback = std::function<void(int)>;
using VoidCallback = std::function<void()>;

void FreeTarget(int) {}

struct Wrapper
{
    Wrapper(int) {}
    template <typename F>
    Wrapper(F&&)
    {
    }
};

struct TplWrapper
{
    template <typename F>
    TplWrapper(F&&)
    {
    }
};

struct PlainWrap
{
    int v;
};

struct Adder
{
    int operator()() const { return 1; }
    int operator+(int v) const { return v; }
};

int operator+(int v, const Adder&) { return v; }

void ByValue(Callback) {}
void ByConstRef(const Callback&) {}
void ByValueStd(std::function<void(int)>) {}
void ByConstRefStd(const std::function<void(int)>&) {}
void FnPtr(void (*)(int)) {}
void ByVoid(VoidCallback) {}
void TakeWrapper(Wrapper) {}
void TakeTplWrapper(TplWrapper) {}
void TakePlain(PlainWrap) {}
void TakeInt(int) {}

void CallLambdaToStdFn()
{
    ByValue([](int) {});
    ByConstRef([](int) {});
    ByValueStd([](int) {});
    ByConstRefStd([](int) {});
}

void CallAddrToStdFn()
{
    ByValue(&FreeTarget);
    ByConstRef(&FreeTarget);
}

void CallBareToStdFn()
{
    ByValue(FreeTarget);
    ByConstRef(FreeTarget);
}

void CallLambdaToFnPtr()
{
    FnPtr([](int) {});
}

void CallAddrToFnPtr() { FnPtr(&FreeTarget); }

void CallBareToFnPtr() { FnPtr(FreeTarget); }

void CallMoveToStdFn()
{
    ByValue(std::move([](int) {}));
    ByConstRef(std::move(&FreeTarget));
}

void CallExplicitToStdFn()
{
    ByValue(Callback([](int) {}));
}

void CallExplicitBraceToStdFn()
{
    ByValue(Callback{[](int) {}});
}

void CallImmediateLambda()
{
    TakeInt([]() { return 1; }());
}

void CallMemberOperator() { TakeInt(Adder{} + 1); }

void CallFreeOperator() { TakeInt(1 + Adder{}); }

void CallExplicitOperatorPlus() { TakeInt(Adder{}.operator+(1)); }

void CallExplicitOperatorCall() { TakeInt(Adder{}.operator()()); }

void CallNullToFnPtr() { FnPtr(nullptr); }

void CallExternalTarget() { ByVoid(&std::abort); }

void CallWrapperInt() { TakeWrapper(Wrapper(42)); }

void CallWrapperExplicit()
{
    TakeWrapper(Wrapper([](int) {}));
}

void CallWrapperImplicit()
{
    TakeWrapper([](int) {});
}

void CallTplWrapperExplicit()
{
    TakeTplWrapper(TplWrapper([](int) {}));
}

void CallTplWrapperImplicit()
{
    TakeTplWrapper([](int) {});
}

void CallPlain() { TakePlain({42}); }
