// alias fixture: the definitions of the handles that are only forward-declared
// in the header. This main file does not include the header, so those targets
// stay deferred in the emitting translation unit. Parse-input DATA, never
// compiled.
struct Named
{
    int n;
};

namespace hid
{
    struct S
    {
        int s;
    };

    enum Color : int
    {
        red,
        green
    };
}

int handle_def_marker() { return 0; }
