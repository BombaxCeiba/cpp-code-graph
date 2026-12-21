// alias fixture: the only translation unit including the handle header, so
// every alias edge is emitted exactly once; none of the targets defined in the
// other main file is visible here. Parse-input DATA, never compiled.
#include "handle.hpp"

int handle_fwd_marker() { return 0; }
