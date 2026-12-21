// alias fixture: a class template's members as type alias targets. Only
// the member written in the template is registered as a symbol, so an
// alias to a member of an instance links only when the instance is an
// explicit specialization, whose members are written out. Parse-input
// DATA, never compiled.
#ifndef ALIAS_MEMBER_HPP
#define ALIAS_MEMBER_HPP

namespace am
{

    struct Plain
    {
        using leaf = int;
        enum Kind
        {
            k0
        };
    };

    template <class T>
    struct Host
    {
        using ptype = T;
        enum class Penum
        {
            pe0
        };
        struct Inner
        {
            using mtype = T;
        };
    };

    template <class T>
    struct Host<T*>
    {
        using ptype = T;
    };

    template <>
    struct Host<char>
    {
        using ptype = char;
        enum class Penum
        {
            pe0
        };
    };

    template struct Host<double>; // explicit instantiation definition

    using PlainLeaf = Plain::leaf;          // member of a plain class
    using PlainKind = Plain::Kind;          // member enum of a plain class
    using ImplicitAlias = Host<int>::ptype; // member of an implicit instance
    using PartialAlias = Host<int*>::ptype; // member of a partial-spec instance
    using ExplicitAlias =
        Host<char>::ptype; // member of an explicit specialization
    using ImplicitEnum =
        Host<int>::Penum; // member enum of an implicit instance
    using ExplicitEnum =
        Host<char>::Penum; // member enum of an explicit specialization
    using InstDefAlias =
        Host<double>::ptype; // member of an explicit instantiation
    using NestedAlias =
        Host<int>::Inner::mtype; // member of a member of an instance

} // namespace am

#endif
