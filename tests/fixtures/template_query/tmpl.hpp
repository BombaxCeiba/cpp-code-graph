#pragma once

namespace tq
{
    void shared_helper();
    void pick(int v);
    void pick(double v);

    template <typename T>
    struct Wrap
    {
        T value;
    };

    void pick(Wrap<int> v);

    template <typename T>
    void blend(T v)
    {
        shared_helper();
        pick(v);
    }

    template <typename T>
    void never_used(T v)
    {
        pick(v);
    }

    template <typename T>
    struct Box
    {
        T    val;
        void run() { pick(val); }
    };

    struct Plain
    {
        template <typename T>
        int tmpl_member(T v)
        {
            pick(v);
            return 1;
        }
    };

    struct OpHost
    {
        void operator<<(int x);
    };

    void caller_int();
    void caller_double();
    void caller_wrap();
    void caller_both();
    void caller_member_int();
    void caller_member_double();
    void only_unresolved_fn();
} // namespace tq
