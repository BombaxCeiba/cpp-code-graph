// alias fixture: a record declared outside the project roots (ext/ is not
// under proj/). Parse-input DATA, never compiled.
#ifndef ALIAS_EXT_HPP
#define ALIAS_EXT_HPP

namespace ext
{
    struct Ext
    {
        int e;
    };
}

#endif
