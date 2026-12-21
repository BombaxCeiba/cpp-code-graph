#include <exception>
#include <functional>
#include <map>
#include <thread>
#include <utility>
#include <vector>

using Callback = std::function<void()>;

void target_fn() {}
void take_int(int value) { (void)value; }
void unresolved_sink(Callback cb);
void queue_job(Callback cb);

void invoke_cb(Callback cb) { cb(); }
void invoke_fn_ptr(void (*cb)(int)) { (void)cb(0); }

struct FieldStore
{
    Callback cb_;
    void     store_assign(Callback cb) { cb_ = std::move(cb); }
    void     store_copy(Callback cb) { cb_ = cb; }
};

void call_field_store()
{
    FieldStore s;
    s.store_assign(&target_fn);
    s.store_copy([] {});
}

struct InitStore
{
    Callback cb_;
    explicit InitStore(Callback cb) : cb_(std::move(cb)) {}
};

void call_init_store()
{
    InitStore s([] {});
}

struct ContainerStore
{
    std::map<int, Callback> routes_;
    std::vector<Callback>   vec_;
    void add_index(int key, Callback cb) { routes_[key] = std::move(cb); }
    void add_push(Callback cb) { vec_.push_back(std::move(cb)); }
};

void call_container_store()
{
    ContainerStore s;
    s.add_index(1, [] {});
    s.add_push(&target_fn);
}

Callback g_store_slot;

void store_global(Callback cb) { g_store_slot = std::move(cb); }
void call_store_global()
{
    store_global([] {});
}

struct FpOpt
{
    void (*fn)(int);
    void* ud;
};

void take_fp_opt(const FpOpt&);
void store_fp_ctx(void (*fn)(int), void* ud)
{
    FpOpt opt{fn, ud};
    take_fp_opt(opt);
}
void call_store_fp_ctx() { store_fp_ctx(&take_int, nullptr); }

void store_capture_queue(Callback task)
{
    queue_job([task] { task(); });
}
void store_thread(Callback task)
{
    std::thread worker([task] { task(); });
    worker.join();
}
void call_capture_queue()
{
    store_capture_queue([] {});
}
void call_store_thread()
{
    store_thread([] {});
}

struct Router
{
    std::map<int, Callback> handlers_;
    void                    register_route(int key, Callback cb)
    {
        handlers_[key] = std::move(cb);
    }
    void post(int key, Callback cb) { register_route(key, std::move(cb)); }
};

void use_router(Router& r)
{
    r.post(1, [] {});
    r.post(2, &target_fn);
}

Callback g_mode_slot;

void invoke_and_store(Callback cb)
{
    cb();
    g_mode_slot = std::move(cb);
}
void call_invoke_and_store()
{
    invoke_and_store([] {});
}

void multi_modes(Callback called, Callback stored)
{
    called();
    g_mode_slot = std::move(stored);
}

void call_multi_modes_shared()
{
    Callback shared = [] {};
    multi_modes(shared, shared);
}

void call_multi_modes_distinct()
{
    multi_modes([] {}, &target_fn);
}

struct FieldRelay
{
    Callback cb_;
    void     set(Callback cb) { cb_ = std::move(cb); }
    void     install() { invoke_cb(cb_); }
};

void call_field_relay()
{
    FieldRelay f;
    f.set([] {});
    f.install();
}

struct ContainerRelay
{
    std::vector<Callback> slots_;
    void                  add(Callback cb) { slots_.push_back(std::move(cb)); }
    void                  install() { invoke_cb(slots_[0]); }
};

void call_container_relay()
{
    ContainerRelay c;
    c.add([] {});
    c.install();
}

void use_global_slot() { invoke_cb(g_store_slot); }

void relay_param(Callback cb) { invoke_cb(std::move(cb)); }
void call_relay_param()
{
    relay_param([] {});
}

Callback make_lambda()
{
    return [] {};
}

void use_factory_arg() { invoke_cb(make_lambda()); }
void use_factory_local()
{
    Callback f = make_lambda();
    invoke_cb(f);
}

template <class F>
void template_relay(F&& f)
{
    invoke_cb(std::forward<F>(f));
}
void call_template_relay()
{
    template_relay([] {});
}

void address_only(Callback cb)
{
    Callback* p = &cb;
    (void)p;
}
void call_address_only()
{
    address_only([] {});
}

template <class F>
void generic_forward(F&& f)
{
    unresolved_sink(std::forward<F>(f));
}
void call_generic_forward()
{
    generic_forward([] {});
}

void noop_sink(Callback cb) { (void)cb; }
void relay_to_noop(Callback cb) { noop_sink(std::move(cb)); }
void call_relay_to_noop()
{
    relay_to_noop([] {});
}

void call_null_cb() { invoke_cb(nullptr); }
void call_out_of_root() { invoke_cb(&std::terminate); }
void call_non_function() { take_int(7); }
void call_fp_invoke() { invoke_fn_ptr(&take_int); }

std::vector<Callback> g_elem_source;

void fill_global_elem_source()
{
    g_elem_source.push_back([] {});
}

void copy_global_elem_source()
{
    std::vector<Callback> local = g_elem_source;
    for (Callback item : local)
    {
        invoke_cb(item);
    }
}

void move_global_elem_source()
{
    std::vector<Callback> local = std::move(g_elem_source);
    for (Callback item : local)
    {
        invoke_cb(item);
    }
}
