#include "../ext/ext.hpp"

ext::Obj g_obj;
// No enclosing function: no call edge could exist here, nothing is counted.
int g_init = g_obj.get();

int use(ext::Obj& o)
{
    // A member call is walked as a call expression plus a member reference,
    // and two written calls on one line: both count as one drop, the way the
    // emitted call edges fold onto one site line. Two different callees on
    // one line stay two drops, the way they stay two edges.
    int sum = o.get() + o.get();
    return sum + ext::free(o.get());
}
