// Callees of the calls fixture live outside the project root proj/: a call to
// any of them never becomes an edge and is counted as one drop per site line.
#pragma once
namespace ext
{
    struct Obj
    {
        int get();
    };
    int        free(int x);
    inline int Obj::get() { return 0; }
    inline int free(int x) { return x; }
}
