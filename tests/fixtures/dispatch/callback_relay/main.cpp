#include <functional>
#include <map>
#include <utility>
#include <vector>

using Callback = std::function<void()>;

using ElemAlias = std::function<void()>;

void sink_known(Callback cb) { (void)cb; }
void sink_elem(Callback cb) { (void)cb; }
void sink_factory(Callback cb) { (void)cb; }
void sink_global(Callback cb) { (void)cb; }
void sink_field(Callback cb) { (void)cb; }
void sink_plain(Callback cb) { (void)cb; }
void fp_target(int value) { (void)value; }

void direct_arg()
{
    sink_plain([] {});
}

void local_relay()
{
    Callback a = [] {};
    sink_known(a);
    Callback b;
    b = [] {};
    sink_known(b);
    Callback c = [] {};
    Callback d = std::move(c);
    sink_known(d);
    Callback e = [] {};
    Callback f = e;
    sink_known(f);
}

struct FieldRelay
{
    Callback cb_;
    FieldRelay() = default;
    explicit FieldRelay(Callback cb) : cb_(std::move(cb)) {}
    void set_copy(Callback cb) { cb_ = std::move(cb); }
    void set_lambda()
    {
        cb_ = [] {};
    }
    void set_plain(Callback cb) { cb_ = cb; }
    void use() { sink_field(cb_); }
};

struct CtorLambdaRelay
{
    Callback cb_;
    explicit CtorLambdaRelay(int) : cb_([] {}) {}
};

struct FpFieldRelay
{
    void (*fn_)(int) = nullptr;
    void set_fp(void (*f)(int)) { fn_ = f; }
};

void field_relay()
{
    FieldRelay a([] {});
    a.use();
    FieldRelay b;
    b.set_copy([] {});
    b.use();
    FieldRelay c;
    c.set_lambda();
    c.use();
    FieldRelay d;
    d.set_plain([] {});
    d.use();
    CtorLambdaRelay t(0);
    FpFieldRelay    fp;
    fp.set_fp(fp_target);
}

struct ContainerRelay
{
    std::map<int, Callback> routes_;
    std::vector<Callback>   vec_;
    std::vector<Callback>   assigned_;
    void                    push_lambda()
    {
        vec_.push_back([] {});
    }
    void push_param(Callback cb) { vec_.push_back(std::move(cb)); }
    void index_lambda(int key)
    {
        routes_[key] = [] {};
    }
    void index_param(int key, Callback cb) { routes_[key] = std::move(cb); }
    void assign_fill(int count, Callback cb)
    {
        assigned_.assign(count, std::move(cb));
    }
    void use_vec() { sink_elem(vec_[0]); }
    void use_assigned() { sink_elem(assigned_[0]); }
    void use_map(int key) { sink_elem(routes_[key]); }
    void run_elem() { vec_[0](); }
};

void container_relay()
{
    ContainerRelay r;
    r.push_lambda();
    r.push_param([] {});
    r.index_lambda(1);
    r.index_param(2, [] {});
    r.assign_fill(3, [] {});
    r.use_vec();
    r.use_map(2);
    r.use_assigned();
    r.run_elem();
}

struct AliasContainer
{
    std::vector<ElemAlias> items_;
    void push(Callback cb) { items_.push_back(std::move(cb)); }
};

void alias_container_relay()
{
    AliasContainer a;
    a.push([] {});
}

void put_container_param(std::vector<ElemAlias>& out, Callback cb)
{
    out.push_back(std::move(cb));
}

void call_put_container_param()
{
    std::vector<ElemAlias> local;
    put_container_param(local, [] {});
}

Callback                g_relay_cb;
std::map<int, Callback> g_relay_map;

void register_relay(Callback cb) { (void)cb; }

void set_global(Callback cb) { g_relay_cb = std::move(cb); }
void set_global_lambda()
{
    g_relay_cb = [] {};
}
void set_global_map(int key, Callback cb) { g_relay_map[key] = std::move(cb); }

void call_global_relay()
{
    set_global([] {});
    set_global_lambda();
    set_global_map(1, [] {});
}

void use_global() { sink_global(g_relay_cb); }
void use_global_map() { sink_global(g_relay_map[1]); }

void relay_param(Callback cb) { sink_known(std::move(cb)); }
void call_relay_param()
{
    relay_param([] {});
}

void plain_relay(Callback cb) { register_relay(std::move(cb)); }
void call_plain_relay()
{
    plain_relay([] {});
}

template <class F>
void tpl_relay(F&& f)
{
    register_relay(std::forward<F>(f));
}

void call_tpl_relay()
{
    tpl_relay([] {});
}

Callback make_lambda()
{
    return [] {};
}
Callback make_from_param(Callback cb) { return cb; }
Callback make_from_local()
{
    Callback local = [] {};
    return local;
}

void use_factory()
{
    Callback f = make_lambda();
    sink_known(f);
    Callback g = make_from_param([] {});
    sink_known(g);
    Callback h = make_from_local();
    sink_known(h);
}

void use_factory_direct() { sink_factory(make_lambda()); }

void use_make_param_direct()
{
    sink_factory(make_from_param([] {}));
}

std::vector<Callback> g_relay_vec;
std::vector<Callback> g_relay_copy;

void push_global_lambda()
{
    g_relay_vec.push_back([] {});
}

void push_global_param(Callback cb) { g_relay_vec.push_back(std::move(cb)); }

void insert_global_lambda()
{
    g_relay_vec.insert(g_relay_vec.begin(), [] {});
}

void assign_global_lambda(int count)
{
    g_relay_vec.assign(count, [] {});
}

void drive_global_writes()
{
    push_global_lambda();
    push_global_param([] {});
    insert_global_lambda();
    assign_global_lambda(2);
}

void use_global_vec() { sink_elem(g_relay_vec[0]); }

void run_global_range()
{
    for (Callback item : g_relay_vec)
    {
        sink_known(item);
    }
}

void copy_to_global_container()
{
    std::vector<Callback> local;
    local.push_back([] {});
    g_relay_copy = local;
}

void closure_var_relay()
{
    auto     lam = [] {};
    Callback init_taken = lam;
    auto     chained = lam;
    Callback copy_taken = chained;
    Callback move_taken = std::move(chained);
    sink_known(init_taken);
    sink_known(copy_taken);
    sink_known(move_taken);
}

struct ClosureContainerStore
{
    std::vector<Callback> items_;
    void                  push_closure_var()
    {
        auto f = [] {};
        items_.push_back(f);
    }
    void use() { sink_elem(items_[0]); }
};

void drive_closure_field_store()
{
    ClosureContainerStore h;
    h.push_closure_var();
    h.use();
}

std::vector<Callback> g_closure_vec;

void push_closure_var_global()
{
    auto f = [] {};
    g_closure_vec.push_back(f);
}

void use_closure_global_vec() { sink_elem(g_closure_vec[0]); }
