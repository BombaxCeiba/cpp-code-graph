// alias fixture: type aliases whose targets take every declared form. The
// project root is proj/; ext/ beside it lies outside the roots. Parse-input
// DATA, never compiled.
#ifndef ALIAS_FORMS_HPP
#define ALIAS_FORMS_HPP

#include "../ext/ext_alias.hpp"

namespace af
{

    namespace inner
    {
        struct Rec
        {
            int v;
        };
    }

    namespace later
    {
        struct Late;
    }

    enum class Hue
    {
        red,
        green
    };

    template <class T>
    struct Box
    {
        T v;
    };

    template <class T>
    struct Holder
    {
        using value_type = T;
    };

    using RecAlias = inner::Rec;      // record in a namespace
    using RecAgain = RecAlias;        // another alias
    using HueAlias = Hue;             // enumeration
    using RecPtr = inner::Rec*;       // pointer wrapper
    using RecRef = const inner::Rec&; // reference wrapper
    using RecArr = inner::Rec[4];     // array wrapper
    using Elab = struct inner::Rec;   // elaborated keyword
    using IntBox = Box<int>;          // class template specialization
    using LateAlias = later::Late;    // project-internal forward declaration
    using ExtAlias = ext::Ext;        // declared outside the project roots
    using Count = int;                // built-in type

} // namespace af

#endif
