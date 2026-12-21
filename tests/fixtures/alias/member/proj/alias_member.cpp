// alias fixture: the only translation unit of the member-target project,
// so every alias edge is emitted exactly once. Parse-input DATA, never
// compiled.
#include "alias_member.hpp"

int alias_member_marker() { return 0; }
