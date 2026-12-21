// alias fixture: the C idiom of a same-name opaque handle, written as
// `typedef struct X X;`. The alias and the record share a name, a namespace and
// a parent, so they differ only by symbol kind: a deferred edge must take the
// record, never the alias itself, and a same-named record in another namespace
// is not the target. Project root: proj/. Parse-input DATA, never compiled.
#ifndef ALIAS_HANDLE_HPP
#define ALIAS_HANDLE_HPP

struct Early
{
    int e;
};
typedef struct Early Early; // defined above in this header

typedef struct Late Late; // defined below in this header
struct Late
{
    int l;
};

typedef struct Named Named; // defined in another main file
typedef struct Never Never; // never defined in the project

namespace hid
{
    typedef struct S S; // defined in another main file
    // C++ names an enumeration before an alias may refer to it; the C idiom
    // `typedef enum Color Color;` then rides on that forward declaration.
    enum Color : int;
    typedef enum Color Color; // defined in another main file
    enum Gone : int;
    typedef enum Gone Gone; // never defined in the project
}

namespace other
{
    struct Named // same bare name, another namespace
    {
        int n;
    };
}

typedef int   Again;
typedef Again Again; // repeated declaration: the target is the alias itself

#endif
