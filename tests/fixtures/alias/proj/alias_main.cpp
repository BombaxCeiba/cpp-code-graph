// alias fixture: the only translation unit including the alias header, so
// every alias edge is emitted exactly once. Parse-input DATA, never compiled.
#include "alias_forms.hpp"

int alias_main_marker() { return 0; }
