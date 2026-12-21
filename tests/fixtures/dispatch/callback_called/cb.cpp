#include <exception>
#include <functional>
#include <typeinfo>

extern "C"
{
    int  EnumWindows(int (*)(void*, long), long);
    void NotInList(int (*)(int));
}

int target_cb(int x) { return x; }
int target_fn_ptr(int x) { return x; }
int shared_cb(void*, long) { return 0; }

template <class T>
bool operator==(const T&, const T&);

template <class T>
bool CompareOnly(T value, T other)
{
    return value == other;
}

template <class F>
int DecltypeOnly(F cb)
{
    return sizeof(decltype(cb(0))) > 0;
}

bool NoexceptOnly(int (*cb)(int)) { return noexcept(cb(1)); }
bool TypeidOnly(int (*cb)(int)) { return typeid(cb(1)) == typeid(int); }

void InvokeParam(int (*cb)(int)) { (void)cb(1); }
void InvokeStdFn(const std::function<int(int)>& cb) { (void)cb(1); }
void InvokeVoid(const std::function<void()>& cb) { cb(); }
void InvokeCmp(int (*cb)(void*, long)) { (void)cb(nullptr, 0); }
void AddressOnly(int (*cb)(int))
{
    int (**p)(int) = &cb;
    (void)p;
}

struct Mat
{
    int operator()(int r) const { return r; }
};

int UseMat(const Mat& bitmap) { return bitmap(5); }

void positive_caller()
{
    InvokeParam(&target_cb);
    InvokeParam(target_fn_ptr);
    InvokeParam([](int x) { return x; });
    InvokeStdFn([](int x) { return x; });
}

void address_only_caller() { AddressOnly(&target_cb); }
void null_caller() { InvokeParam(nullptr); }
void not_listed_caller() { NotInList(&target_cb); }
void root_outside_caller() { InvokeVoid(&std::terminate); }
void use_mat_caller()
{
    Mat m;
    (void)UseMat(m);
}
void compare_caller() { (void)CompareOnly(1, 2); }
void decltype_caller()
{
    (void)DecltypeOnly([](int x) { return x; });
}
void noexcept_caller() { NoexceptOnly(&target_cb); }
void typeid_caller() { (void)TypeidOnly(&target_cb); }
// clang-format off
void mixed_install() { EnumWindows(shared_cb, 0); InvokeCmp(shared_cb); }
// clang-format on
