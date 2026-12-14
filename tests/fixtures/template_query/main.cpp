#include "tmpl.hpp"

namespace ext
{
    void unindexed_sink(int);
}

namespace tq
{
    void shared_helper() {}
    void pick(int) {}
    void pick(double) {}
    void pick(Wrap<int>) {}

    void OpHost::operator<<(int x) { pick(x); }

    void caller_int()
    {
        blend(1);
        Box<int> b{1};
        b.run();
    }

    void caller_double() { blend(1.5); }

    void caller_wrap() { blend(Wrap<int>{3}); }

    void caller_both()
    {
        blend(2);
        blend(2.5);
    }

    void caller_member_int()
    {
        Plain p;
        pick(p.tmpl_member(1));
    }

    void caller_member_double()
    {
        Plain p;
        pick(p.tmpl_member(2.5));
    }

    void only_unresolved_fn() { ext::unindexed_sink(7); }
} // namespace tq
