#include <functional>
#include <map>
#include <thread>
#include <utility>
#include <vector>

using Callback = std::function<void()>;

void sink_known(Callback cb) { (void)cb; }
void sink_unknown(Callback cb);
void take_int(int value);

struct StoreField
{
    Callback cb_;
    void     store_assign(Callback cb) { cb_ = std::move(cb); }
    void     store_copy(Callback cb) { cb_ = cb; }
};

struct InitStore
{
    Callback cb_;
    explicit InitStore(Callback cb) : cb_(std::move(cb)) {}
};

struct Registry
{
    std::map<int, Callback> routes_;
    std::vector<Callback>   vec_;

    void store_index(int key, Callback cb) { routes_[key] = std::move(cb); }
    void store_push(Callback cb) { vec_.push_back(std::move(cb)); }
    void store_assign_fill(int count, Callback cb)
    {
        vec_.assign(count, std::move(cb));
    }
    void store_param_push(std::vector<Callback>& out, Callback cb)
    {
        out.push_back(std::move(cb));
    }
    void store_param_index(std::map<int, Callback>& out, int key, Callback cb)
    {
        out[key] = std::move(cb);
    }
};

struct NestedRegistry
{
    std::map<int, std::vector<Callback>> pending_;
    void                                 enqueue(int key, Callback work)
    {
        pending_[key].emplace_back(std::move(work));
    }
};

Callback g_hook;
void     store_global(Callback cb) { g_hook = std::move(cb); }

struct OptCb
{
    Callback cb;
    int      tag;
};

struct OptFp
{
    void (*fn)(int);
    void* ud;
};

void take_opt_cb(const OptCb&);
void take_opt_fp(const OptFp&);

void store_member_local(Callback cb)
{
    OptCb holder;
    holder.cb = std::move(cb);
}

void store_aggregate_cb(Callback cb, int tag)
{
    OptCb holder{std::move(cb), tag};
    take_opt_cb(holder);
}

void store_aggregate_fp(void (*fn)(int), void* ud)
{
    OptFp holder{fn, ud};
    take_opt_fp(holder);
}

struct FpField
{
    void (*fn_)(int) = nullptr;
    void store_fp(void (*fn)(int)) { fn_ = fn; }
};

struct NotifyState
{
    void (*fn)(int);
    void* ud;
};

NotifyState g_notify;
void store_notify_brace(void (*fn)(int), void* ud) { g_notify = {fn, ud}; }

void queue_job(Callback cb);

void store_capture_queue(Callback task)
{
    queue_job([task] { task(); });
}

void store_thread(Callback task)
{
    std::thread worker([task] { task(); });
    worker.join();
}

void forward_known(Callback cb) { sink_known(std::move(cb)); }
void forward_plain(Callback cb) { sink_known(cb); }
void forward_unknown(Callback cb) { sink_unknown(cb); }

struct Holder
{
    Callback cb_;
    explicit Holder(Callback cb) : cb_(std::move(cb)) {}
};

void forward_ctor(Callback cb)
{
    Holder holder(std::move(cb));
    (void)holder;
}

template <class F>
void template_forward_known(F&& f)
{
    sink_known(std::forward<F>(f));
}

void instantiate_template_known()
{
    template_forward_known([] {});
}

template <class F>
void template_forward_unknown(F&& f)
{
    sink_unknown(std::forward<F>(f));
}

void instantiate_template_unknown()
{
    template_forward_unknown([] {});
}

struct IntStore
{
    int  value_ = 0;
    void store_int(int value) { value_ = value; }
};

struct DepHandler
{
    void reg(Callback cb) { (void)cb; }
};

template <class H>
void post_dep(H& handler, Callback cb)
{
    handler.reg(cb);
}

void instantiate_post_dep()
{
    DepHandler handler;
    post_dep(handler, [] {});
}

struct TagA
{
};
struct TagB
{
};

void impl_overload(TagA, Callback cb) { cb(); }
void impl_overload(TagB, Callback cb) { (void)cb; }

template <class Tag>
void dispatch_overload(Tag tag, Callback cb)
{
    impl_overload(tag, cb);
}

void instantiate_overload_a()
{
    dispatch_overload(TagA{}, [] {});
}

void instantiate_overload_b()
{
    dispatch_overload(TagB{}, [] {});
}

// clang-format off
void instantiate_overload_same_line()
{
    dispatch_overload(TagA{}, [] {}); dispatch_overload(TagB{}, [] {});
}
// clang-format on

void relay_target(TagA, Callback cb) { (void)cb; }
void relay_target(TagB, Callback cb) { cb(); }

template <class Tag>
void inner_template_relay(Tag tag, Callback cb)
{
    relay_target(tag, cb);
}

template <class Tag>
void outer_template_relay(Tag tag, Callback cb)
{
    inner_template_relay(tag, cb);
}

void instantiate_outer_relay_a()
{
    outer_template_relay(TagA{}, [] {});
}

void instantiate_outer_relay_b()
{
    outer_template_relay(TagB{}, [] {});
}

struct PlainTag
{
};

void eat_tag(PlainTag tag) { (void)tag; }

template <class Tag>
void pass_tag_by_val(Tag tag, Callback cb)
{
    eat_tag(tag);
    (void)cb;
}

template <class Tag>
void pass_tag_by_move(Tag tag, Callback cb)
{
    eat_tag(std::move(tag));
    (void)cb;
}

void instantiate_pass_tag()
{
    PlainTag tag;
    pass_tag_by_val(tag, [] {});
    pass_tag_by_move(tag, [] {});
}

template <class T>
void spec_target_fn(T value, Callback cb);

template <>
void spec_target_fn<int>(int value, Callback cb)
{
    (void)value;
    cb();
}

void forward_to_spec(Callback cb) { spec_target_fn(1, cb); }

template <class T>
void spec_undef_target(T value, Callback cb)
{
    (void)value;
    cb();
}

template <>
void spec_undef_target<int>(int value, Callback cb);

void forward_to_spec_undef(Callback cb) { spec_undef_target(1, cb); }

void sink_container(std::vector<Callback>& items) { (void)items; }

struct ContainerFieldStore
{
    std::vector<Callback> slots_;
    void                  assign_container_param(std::vector<Callback> items)
    {
        slots_ = std::move(items);
    }
};

void forward_container_param(std::vector<Callback>& items)
{
    sink_container(items);
}

void store_local_only(Callback cb)
{
    Callback copy = std::move(cb);
    (void)copy;
}

void address_only(Callback cb)
{
    Callback* ptr = &cb;
    (void)ptr;
}

void pass_int(int value) { take_int(value); }

template <class F>
struct OnExitBrace
{
    F cb_;
    explicit OnExitBrace(F&& cb) : cb_{std::forward<F>(cb)} {}
};

struct CtorTemplateGuard
{
    Callback cb_;
    template <class F>
    explicit CtorTemplateGuard(F&& cb) : cb_(std::forward<F>(cb))
    {
    }
};

template <class Function>
struct ApplyWrapper
{
    Function fn_;
};

template <class Function>
ApplyWrapper<Function> make_apply(Function&& f)
{
    return ApplyWrapper<Function>{std::forward<Function>(f)};
}

template <class T>
struct TemplateCtorForward
{
    explicit TemplateCtorForward(Callback cb) { sink_unknown(cb); }
};

template <class T>
struct TemplateMethodForward
{
    void forward_unresolved(Callback cb) { sink_unknown(cb); }
};

struct CtorTemplateForward
{
    template <class F>
    explicit CtorTemplateForward(Callback cb, F&& tag)
    {
        (void)tag;
        sink_unknown(cb);
    }
};

void unevaluated_only(Callback cb, StoreField& holder)
{
    using SinkDecl = decltype(sink_known(cb));
    using AssignDecl = decltype(holder.cb_ = cb);
    (void)sizeof(SinkDecl*);
    (void)sizeof(AssignDecl);
}
