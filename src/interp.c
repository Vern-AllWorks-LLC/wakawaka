/* interp.c — tree-walking evaluator. */
#include "waka.h"
#include <math.h>
#include <ctype.h>
#include <errno.h>

Sym *S_self, *S_super, *S_new, *S_value, *S_len, *S_main, *S_run, *S_send, *S_underscore, *S_key, *S_reverse,
    *S_sep, *S_end, *S_memoize, *S_deprecated, *S_variant, *S_default, *S_init, *S_message, *S_text, *S_name,
    *S_description, *S_fn, *S_tools, *S_model, *S_system;
static Sym *S_chan, *S_recv, *S_tostring, *S_iter, *S_ctor_init;

static void syms_init(void) {
    static int done = 0;
    if (done) return;
    done = 1;
    S_self = sym_c("self"); S_super = sym_c("super"); S_new = sym_c("new"); S_value = sym_c("value");
    S_len = sym_c("len"); S_main = sym_c("main"); S_run = sym_c("run"); S_send = sym_c("send");
    S_underscore = sym_c("_"); S_key = sym_c("key"); S_reverse = sym_c("reverse"); S_sep = sym_c("sep");
    S_end = sym_c("end"); S_memoize = sym_c("memoize"); S_deprecated = sym_c("deprecated");
    S_variant = sym_c("_variant"); S_default = sym_c("default"); S_init = sym_c("init");
    S_message = sym_c("message"); S_text = sym_c("text"); S_name = sym_c("name");
    S_description = sym_c("description"); S_fn = sym_c("fn"); S_tools = sym_c("tools");
    S_model = sym_c("model"); S_system = sym_c("system");
    S_chan = sym_c("chan"); S_recv = sym_c("recv"); S_tostring = sym_c("toString"); S_iter = sym_c("iter");
    S_ctor_init = sym_c("init");
}

/* ═══════════════════════════ environments ═════════════════════════════ */
Env *env_new(Env *parent) {
    Env *e = (Env *)gc_alloc(sizeof(Env), GC_SCAN);
    e->parent = parent;
    return e;
}

static void env_reindex(Env *e) {
    int i;
    e->icap = 64;
    while (e->icap < e->n * 2) e->icap *= 2;
    e->idx = (int32_t *)gc_alloc(sizeof(int32_t) * (size_t)e->icap, GC_ATOMIC);
    for (i = 0; i < e->icap; i++) e->idx[i] = -1;
    for (i = 0; i < e->n; i++) {
        uint32_t s = e->slots[i].name->hash & (uint32_t)(e->icap - 1);
        while (e->idx[s] >= 0) s = (s + 1) & (uint32_t)(e->icap - 1);
        e->idx[s] = i;
    }
}

Slot *env_find_local(Env *e, Sym *name) {
    int i;
    if (e->idx) {
        uint32_t s = name->hash & (uint32_t)(e->icap - 1);
        for (;;) {
            int32_t ix = e->idx[s];
            if (ix < 0) return NULL;
            if (e->slots[ix].name == name) return &e->slots[ix];
            s = (s + 1) & (uint32_t)(e->icap - 1);
        }
    }
    for (i = e->n - 1; i >= 0; i--) if (e->slots[i].name == name) return &e->slots[i];
    return NULL;
}

Slot *env_find(Env *e, Sym *name) {
    for (; e; e = e->parent) {
        Slot *s = env_find_local(e, name);
        if (s) return s;
    }
    return NULL;
}

void env_define(Env *e, Sym *name, Value v, int flags) {
    Slot *s = env_find_local(e, name);
    if (s) { s->v = v; s->flags = (uint32_t)flags; return; }
    if (e->n == e->cap) {
        int nc = e->cap ? e->cap * 2 : 4;
        Slot *ns = (Slot *)gc_alloc(sizeof(Slot) * (size_t)nc, GC_SCAN);
        if (e->n) memcpy(ns, e->slots, sizeof(Slot) * (size_t)e->n);
        e->slots = ns;
        e->cap = nc;
    }
    e->slots[e->n].name = name;
    e->slots[e->n].v = v;
    e->slots[e->n].flags = (uint32_t)flags;
    e->n++;
    if (e->idx) {
        if (e->n * 2 > e->icap) env_reindex(e);
        else {
            uint32_t s2 = name->hash & (uint32_t)(e->icap - 1);
            while (e->idx[s2] >= 0) s2 = (s2 + 1) & (uint32_t)(e->icap - 1);
            e->idx[s2] = e->n - 1;
        }
    } else if (e->n > 12) env_reindex(e);
}

int env_assign(Ctx *T, Env *e, Sym *name, Value v) {
    Slot *s = env_find(e, name);
    if (s) {
        if (s->flags & SLOT_CONST) {
            rt_error_kind(T, "type", "cannot reassign immutable variable '%s' (declare it with 'var' instead of 'let')", name->name);
            return -1;
        }
        s->v = v;
        return 0;
    }
    env_define(e, name, v, 0);
    return 0;
}

/* ═══════════════════════════ errors ═══════════════════════════════════ */
static void snapshot_trace(Ctx *T) {
    int i;
    T->ntrace = T->nstack < MAX_TRACE ? T->nstack : MAX_TRACE;
    for (i = 0; i < T->ntrace; i++) T->trace[i] = T->stack[i];
}

static Value set_error(Ctx *T, Sig sig, const char *kind, const char *fmt, va_list ap) {
    char buf[2048];
    if (T->sig == SIG_ERROR || T->sig == SIG_PANIC) return NONEV;
    vsnprintf(buf, sizeof buf, fmt, ap);
    T->sig = sig;
    T->errmsg = str_c(buf);
    T->errkind = kind;
    T->errfile = T->file;
    T->errline = T->line;
    T->errcol = T->col;
    snapshot_trace(T);
    return NONEV;
}
Value rt_error(Ctx *T, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    set_error(T, SIG_ERROR, "runtime", fmt, ap);
    va_end(ap);
    return NONEV;
}
Value rt_error_kind(Ctx *T, const char *kind, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    set_error(T, SIG_ERROR, kind, fmt, ap);
    va_end(ap);
    return NONEV;
}
Value rt_panic(Ctx *T, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    set_error(T, SIG_PANIC, "panic", fmt, ap);
    va_end(ap);
    return NONEV;
}

#define AT(T, n) do { (T)->line = (n)->line; (T)->col = (n)->col; if ((n)->file) (T)->file = (n)->file; } while (0)

/* ═══════════════════════════ ticks & limits ═══════════════════════════ */
void interp_tick(Ctx *T) {
    Policy *p = T->I->policy;
    if ((++T->ticks & 255) != 0) return;
    if (gil_waiters) gil_yield(T->th);
    if (gc_over_limit) {
        gc_collect();
        if (gc_heap_bytes() > (p && p->max_memory ? p->max_memory : (size_t)-1)) {
            gc_over_limit = 0;
            rt_error_kind(T, "limit", "memory limit exceeded (%zu MB)", (p ? p->max_memory : 0) >> 20);
            return;
        }
        gc_over_limit = 0;
    }
    if (p && p->interrupt) {
        p->interrupt = 0;
        rt_error_kind(T, "interrupted", "execution was interrupted by the host");
        return;
    }
    if (p && p->deadline > 0 && plat_monotonic() > p->deadline) {
        rt_error_kind(T, "limit", "time limit of %g seconds exceeded", p->timeout);
        return;
    }
    if (p && p->max_steps) {
        p->steps += 256;
        if (p->steps > p->max_steps) rt_error_kind(T, "limit", "step limit exceeded (%lld steps)", (long long)p->max_steps);
    }
}

/* ═══════════════════════════ helpers ══════════════════════════════════ */
Value mk_builtin_sym(Sym *name, BuiltinFn fn, Value self) {
    Builtin *b = (Builtin *)gc_alloc(sizeof(Builtin), GC_SCAN);
    b->name = name;
    b->fn = fn;
    b->self = self;
    return v_obj(T_BUILTIN, b);
}
Value mk_builtin(const char *name, BuiltinFn fn, Value self) { return mk_builtin_sym(sym_c(name), fn, self); }

static Value mk_bound(Value fn, Value self) {
    Bound *b = (Bound *)gc_alloc(sizeof(Bound), GC_SCAN);
    b->fn = fn;
    b->self = self;
    return v_obj(T_BOUND, b);
}

static Value mk_func(Node *decl, Env *env, Sym *name, Class *owner) {
    Func *f = (Func *)gc_alloc(sizeof(Func), GC_SCAN);
    int i;
    f->decl = decl;
    f->env = env;
    f->name = name;
    f->owner = owner;
    for (i = 0; i < decl->ndecos; i++) {
        if (decl->decos[i] == S_memoize) f->flags |= 1;
        if (decl->decos[i] == S_deprecated) f->flags |= 2;
    }
    return v_obj(T_FUNC, f);
}

static Slot *class_find_method_slot(Class *c, Sym *name) {
    for (; c; c = c->parent) {
        int i;
        for (i = 0; i < c->nmethods; i++) if (c->methods[i].name == name) return &c->methods[i];
    }
    return NULL;
}
static Value *class_find_method(Class *c, Sym *name) {
    Slot *s = class_find_method_slot(c, name);
    return s ? &s->v : NULL;
}
static Value *class_find_static(Class *c, Sym *name) {
    for (; c; c = c->parent) {
        int i;
        for (i = 0; i < c->nstatics; i++) if (c->statics[i].name == name) return &c->statics[i].v;
    }
    return NULL;
}
static void slots_put(Slot **arr, int *n, int *cap, Sym *name, Value v) {
    int i;
    for (i = 0; i < *n; i++) if ((*arr)[i].name == name) { (*arr)[i].v = v; return; }
    if (*n == *cap) {
        int nc = *cap ? *cap * 2 : 8;
        Slot *ns = (Slot *)gc_alloc(sizeof(Slot) * (size_t)nc, GC_SCAN);
        if (*n) memcpy(ns, *arr, sizeof(Slot) * (size_t)*n);
        *arr = ns;
        *cap = nc;
    }
    (*arr)[*n].name = name;
    (*arr)[*n].v = v;
    (*arr)[*n].flags = 0;
    (*n)++;
}
static void class_add_method(Class *c, Sym *name, Value fn) { slots_put(&c->methods, &c->nmethods, &c->capm, name, fn); }
static void class_add_static(Class *c, Sym *name, Value v) { slots_put(&c->statics, &c->nstatics, &c->caps, name, v); }

static Slot *inst_field(Inst *in, Sym *name) {
    int i;
    for (i = 0; i < in->n; i++) if (in->fields[i].name == name) return &in->fields[i];
    return NULL;
}
static void inst_set(Inst *in, Sym *name, Value v) { slots_put(&in->fields, &in->n, &in->cap, name, v); }

static Class *class_new(Sym *name) {
    Class *c = (Class *)gc_alloc(sizeof(Class), GC_SCAN);
    c->name = name;
    return c;
}

static int class_is_sub(Class *c, Class *of) {
    for (; c; c = c->parent) if (c == of) return 1;
    return 0;
}

Value native_new(const NativeType *t, void *ptr) {
    Native *n = (Native *)gc_alloc_fin(sizeof(Native), GC_SCAN, t->finalize ? FIN_NATIVE : FIN_NONE);
    n->type = t;
    n->ptr = ptr;
    return v_obj(T_NATIVE, n);
}

/* super reference: native object holding (self, class) */
static Value super_getattr(Ctx *T, Value self, Sym *name, int *found);
static const NativeType SUPER_T = { "super", super_getattr, NULL, NULL };
static Value super_getattr(Ctx *T, Value sv, Sym *name, int *found) {
    Native *n = AS_NATIVE(sv);
    Class *c = (Class *)n->ptr;
    Value *m = c ? class_find_method(c, name) : NULL;
    (void)T;
    if (!m) { *found = 0; return NONEV; }
    *found = 1;
    return mk_bound(*m, n->data);
}

/* ═══════════════════════════ calls ════════════════════════════════════ */
Value kwarg(Args *a, const char *name) {
    int i;
    Sym *s = sym_c(name);
    Value none = v_none();
    for (i = 0; i < a->nkw; i++) if (a->kwn[i] == s) return a->kwv[i];
    none.aux = 1;
    return none;
}
int has_kw(Args *a, const char *name) {
    int i;
    Sym *s = sym_c(name);
    for (i = 0; i < a->nkw; i++) if (a->kwn[i] == s) return 1;
    return 0;
}
int arg_present(Args *a, int i, const char *kwname) {
    if (i >= 0 && i < a->argc) return 1;
    return kwname ? has_kw(a, kwname) : 0;
}
Value argn(Args *a, int i, const char *kwname) {
    if (i >= 0 && i < a->argc) return a->argv[i];
    if (kwname) return kwarg(a, kwname);
    return v_none();
}

static int args_into_env(Ctx *T, Func *f, Args *a, Env *env, Value self) {
    Node *d = f->decl;
    NodeList *ps = &d->l1;
    int i, pi = 0, nparams = ps->n;
    int variadic = -1;
    Node *vparam = NULL;
    if (self.t != T_NONE || (self.aux == 2)) env_define(env, S_self, self, 0);
    for (i = 0; i < nparams; i++) {
        Node *p = ps->items[i];
        if (p->name == S_self) continue;
        if (p->flags & NF_VARIADIC) { variadic = i; vparam = p; continue; }
        if (pi < a->argc) {
            if (p->nsyms) {   /* |(a, b)| destructuring */
                Value v = a->argv[pi];
                Value *items = NULL;
                int64_t n = 0, k;
                if (v.t == T_LIST) { items = AS_LIST(v)->items; n = AS_LIST(v)->len; }
                else if (v.t == T_TUPLE) { items = AS_TUPLE(v)->items; n = AS_TUPLE(v)->len; }
                for (k = 0; k < p->nsyms; k++) env_define(env, p->syms[k], k < n ? items[k] : v_none(), 0);
            } else env_define(env, p->name, a->argv[pi], 0);
            pi++;
        } else {
            int k, found = 0;
            for (k = 0; k < a->nkw; k++) {
                if (a->kwn[k] == p->name) { env_define(env, p->name, a->kwv[k], 0); found = 1; break; }
            }
            if (!found) {
                if (p->a) {
                    Value dv = eval(T, p->a, env);
                    if (T->sig) return -1;
                    env_define(env, p->name, dv, 0);
                } else if ((p->type && p->type->nullable) || d->kind == N_CLOSURE) {
                    env_define(env, p->name, v_none(), 0);
                } else {
                    rt_error_kind(T, "type", "%s() missing required argument '%s'",
                                  f->name ? f->name->name : "<closure>", p->name->name);
                    return -1;
                }
            }
        }
    }
    if (variadic >= 0) {
        Value rest = list_new(a->argc > pi ? a->argc - pi : 4);
        for (; pi < a->argc; pi++) list_push(rest, a->argv[pi]);
        env_define(env, vparam->name, rest, 0);
    } else if (pi < a->argc) {
        int expected = 0;
        for (i = 0; i < nparams; i++) if (ps->items[i]->name != S_self) expected++;
        if (d->kind != N_CLOSURE || a->argc > expected) {
            rt_error_kind(T, "type", "%s() takes %d argument%s but %d %s given", f->name ? f->name->name : "<closure>",
                          expected, expected == 1 ? "" : "s", a->argc, a->argc == 1 ? "was" : "were");
            return -1;
        }
    }
    for (i = 0; i < a->nkw; i++) {
        int k, ok = 0;
        for (k = 0; k < nparams; k++) if (ps->items[k]->name == a->kwn[i]) { ok = 1; break; }
        if (!ok) {
            rt_error_kind(T, "type", "%s() got an unexpected keyword argument '%s'",
                          f->name ? f->name->name : "<closure>", a->kwn[i]->name);
            return -1;
        }
    }
    return 0;
}

static void run_defers(Ctx *T, Defer *list) {
    while (list) {
        Defer *d = list;
        Sig saved = T->sig;
        Value sv = T->sigval;
        Sym *lab = T->label;
        list = d->next;
        T->sig = SIG_NONE;
        if (d->expr) {
            if (d->expr->kind == N_BLOCK) exec_stmt(T, d->expr, d->env);
            else eval(T, d->expr, d->env);
        }
        if (T->sig == SIG_ERROR || T->sig == SIG_PANIC || T->sig == SIG_EXIT) {
            if (saved == SIG_ERROR || saved == SIG_PANIC) { T->sig = saved; T->sigval = sv; }
            continue;   /* error in defer replaces a normal return */
        }
        T->sig = saved;
        T->sigval = sv;
        T->label = lab;
    }
}

static Value exec_body(Ctx *T, Node *body, Env *env) {
    /* returns implicit value of a trailing expression statement */
    Value last = v_none();
    int i;
    if (body->kind != N_BLOCK) return eval(T, body, env);
    for (i = 0; i < body->l1.n; i++) {
        Node *s = body->l1.items[i];
        if (i == body->l1.n - 1 && s->kind == N_EXPR) {
            last = eval(T, s->a, env);
        } else exec_stmt(T, s, env);
        if (T->sig) return v_none();
    }
    return last;
}

static Value memo_key(Ctx *T, Args *a) {
    SB sb;
    int i;
    sb_init(&sb);
    for (i = 0; i < a->argc; i++) { value_repr(T, a->argv[i], &sb); sb_putc(&sb, '\x1f'); }
    for (i = 0; i < a->nkw; i++) { sb_puts(&sb, a->kwn[i]->name); sb_putc(&sb, '='); value_repr(T, a->kwv[i], &sb); sb_putc(&sb, '\x1f'); }
    return str_from_sb(&sb);
}

static Class *cur_owner_tls(Ctx *T);
static Value call_func(Ctx *T, Func *f, Args *a, Value self) {
    Env *env;
    Value result, key = v_none();
    Defer *saved_defers;
    Node *d = f->decl;
    Value saved_owner;
    if (T->depth >= T->I->max_depth)
        return rt_error_kind(T, "limit", "maximum recursion depth (%d) exceeded in %s()", T->I->max_depth,
                             f->name ? f->name->name : "<closure>");
    if (!(d->flags & NF_HASBODY) && d->kind == N_FN) {
        if (d->flags & NF_ABSTRACT)
            return rt_error_kind(T, "type", "abstract method '%s' is not implemented by %s", f->name->name, self.t == T_INST ? AS_INST(self)->cls->name->name : "this class");
        return rt_error_kind(T, "type", "function '%s' has no body", f->name->name);
    }
    if (f->flags & 2) {
        char msg[256];
        snprintf(msg, sizeof msg, "[deprecated] '%s' is deprecated\n", f->name ? f->name->name : "?");
        sink_write(T->I, 1, msg, strlen(msg));
        f->flags &= ~2;
    }
    if (f->flags & 1) {
        Value hit;
        key = memo_key(T, a);
        if (f->memo && map_get(NULL, v_obj(T_MAP, f->memo), key, &hit)) return hit;
    }
    interp_tick(T);
    if (T->sig) return NONEV;
    env = env_new(f->env);
    if (args_into_env(T, f, a, env, self) < 0) return NONEV;
    if (T->nstack < MAX_TRACE) {
        Frame *fr = &T->stack[T->nstack];
        fr->fn = f->name ? f->name->name : "<closure>";
        fr->file = T->file;
        fr->line = T->line;
    }
    T->nstack++;
    T->depth++;
    saved_defers = T->defers;
    T->defers = NULL;
    saved_owner = T->self_cls_hint;
    T->self_cls_hint = f->owner ? v_obj(T_CLASS, f->owner) : v_none();
    result = exec_body(T, d->a, env);
    if (T->sig == SIG_RETURN) { result = T->sigval; T->sig = SIG_NONE; T->sigval = v_none(); }
    if (T->defers) run_defers(T, T->defers);
    T->defers = saved_defers;
    T->self_cls_hint = saved_owner;
    T->depth--;
    T->nstack--;
    if (T->sig == SIG_BREAK || T->sig == SIG_CONTINUE) {
        T->sig = SIG_NONE;
        return rt_error(T, "'break' or 'continue' used outside of a loop");
    }
    if (T->sig) return NONEV;
    if (f->flags & 1) {
        if (!f->memo) f->memo = AS_MAP(map_new());
        map_set(T, v_obj(T_MAP, f->memo), key, result);
    }
    (void)cur_owner_tls;
    return result;
}
static Class *cur_owner_tls(Ctx *T) { return T->self_cls_hint.t == T_CLASS ? AS_CLASS(T->self_cls_hint) : NULL; }

Value call_value(Ctx *T, Value fn, Args *a) {
    switch (fn.t) {
    case T_FUNC: return call_func(T, AS_FUNC(fn), a, v_none());
    case T_BUILTIN: {
        Builtin *b = AS_BUILTIN(fn);
        Value r;
        if (T->nstack < MAX_TRACE) { T->stack[T->nstack].fn = b->name->name; T->stack[T->nstack].file = T->file; T->stack[T->nstack].line = T->line; }
        T->nstack++;
        r = b->fn(T, b->self, a);
        T->nstack--;
        return r;
    }
    case T_BOUND: {
        Bound *b = AS_BOUND(fn);
        if (b->fn.t == T_FUNC) {
            Value s = b->self;
            if (s.t == T_NONE) s.aux = 2;
            return call_func(T, AS_FUNC(b->fn), a, s);
        }
        return call_value(T, b->fn, a);
    }
    case T_CLASS: {
        Class *c = AS_CLASS(fn);
        if (c->flags & CLS_VARIANT) {
            /* enum variant constructor */
            Inst *in = (Inst *)gc_alloc(sizeof(Inst), GC_SCAN);
            in->cls = c;
            if (a->argc != c->nvariant_fields)
                return rt_error_kind(T, "type", "variant %s expects %d value%s, got %d", c->name->name,
                                     c->nvariant_fields, c->nvariant_fields == 1 ? "" : "s", a->argc);
            inst_set(in, S_variant, c->name->str);
            if (c->nvariant_fields == 1) inst_set(in, S_value, a->argv[0]);
            else inst_set(in, S_value, list_from(a->argv, a->argc));
            return v_obj(T_INST, in);
        }
        return instantiate(T, c, a);
    }
    case T_NATIVE: case T_INST: {
        int handled = 0;
        Value r;
        if (fn.t == T_INST) {
            Value *m = class_find_method(AS_INST(fn)->cls, sym_c("operator()"));
            if (m) return call_func(T, AS_FUNC(*m), a, fn);
        }
        r = ffi_call(T, fn, a, &handled);
        if (handled) return r;
        break;
    }
    default: break;
    }
    if (fn.t == T_NONE) return rt_error_kind(T, "type", "called none as a function (is the name defined and returning a function?)");
    return rt_error_kind(T, "type", "value of type %s is not callable", type_name(fn));
}

Value call0(Ctx *T, Value fn) { Args a; memset(&a, 0, sizeof a); return call_value(T, fn, &a); }
Value call1(Ctx *T, Value fn, Value x) { Args a; Value v[1]; memset(&a, 0, sizeof a); v[0] = x; a.argc = 1; a.argv = v; return call_value(T, fn, &a); }
Value call2(Ctx *T, Value fn, Value x, Value y) { Args a; Value v[2]; memset(&a, 0, sizeof a); v[0] = x; v[1] = y; a.argc = 2; a.argv = v; return call_value(T, fn, &a); }

/* ═══════════════════════════ classes ══════════════════════════════════ */
static void init_fields(Ctx *T, Class *c, Inst *in) {
    int i;
    if (c->parent) init_fields(T, c->parent, in);
    CHECKV(T);
    if (!c->decl) return;
    for (i = 0; i < c->decl->l1.n; i++) {
        Node *f = c->decl->l1.items[i];
        Value v = v_none();
        if (f->kind != N_FIELD || (f->flags & NF_STATIC)) continue;
        if (f->a) {
            v = eval(T, f->a, c->env);
            CHECKV(T);
        }
        inst_set(in, f->name, v);
    }
}

Value instantiate(Ctx *T, Class *c, Args *a) {
    Inst *in;
    Value iv, *ctor;
    if (c->flags & CLS_INTERFACE) return rt_error_kind(T, "type", "cannot instantiate interface '%s'", c->name->name);
    if (c->flags & CLS_ENUM) return rt_error_kind(T, "type", "cannot instantiate enum '%s' directly; use one of its variants", c->name->name);
    in = (Inst *)gc_alloc(sizeof(Inst), GC_SCAN);
    in->cls = c;
    iv = v_obj(T_INST, in);
    init_fields(T, c, in);
    CHECK(T);
    ctor = class_find_method(c, S_new);
    if (!ctor) ctor = class_find_method(c, S_ctor_init);
    if (ctor && ctor->t == T_FUNC) {
        Value r = call_func(T, AS_FUNC(*ctor), a, iv);
        CHECK(T);
        if (r.t == T_INST) return r;
        return iv;
    }
    /* no constructor: positional args fill fields in order, keywords by name */
    {
        int i, k;
        if (a->argc > in->n)
            return rt_error_kind(T, "type", "%s has %d field%s but %d positional argument%s were given", c->name->name,
                                 in->n, in->n == 1 ? "" : "s", a->argc, a->argc == 1 ? "" : "s");
        for (i = 0; i < a->argc; i++) in->fields[i].v = a->argv[i];
        for (k = 0; k < a->nkw; k++) {
            Slot *s = inst_field(in, a->kwn[k]);
            if (!s) return rt_error_kind(T, "type", "%s has no field '%s'", c->name->name, a->kwn[k]->name);
            s->v = a->kwv[k];
        }
    }
    return iv;
}

static void exec_classlike(Ctx *T, Node *n, Env *env, int flags) {
    Class *c = class_new(n->name);
    int i;
    c->decl = n;
    c->env = env;
    c->flags = flags;
    if (n->str) {
        Slot *ps = env_find(env, sym_c(n->str));
        if (!ps || ps->v.t != T_CLASS) { AT(T, n); rt_error_kind(T, "name", "parent class '%s' is not defined", n->str); return; }
        c->parent = AS_CLASS(ps->v);
    }
    if (n->flags & NF_ABSTRACT) c->flags |= CLS_ABSTRACT;
    for (i = 0; i < n->l2.n; i++) {
        Node *m = n->l2.items[i];
        Value fv = mk_func(m, env, m->name, c);
        class_add_method(c, m->name, fv);
    }
    for (i = 0; i < n->l1.n; i++) {
        Node *f = n->l1.items[i];
        if (f->kind == N_FIELD && (f->flags & NF_STATIC)) {
            Value v = f->a ? eval(T, f->a, env) : v_none();
            CHECKV(T);
            class_add_static(c, f->name, v);
        }
    }
    env_define(env, n->name, v_obj(T_CLASS, c), 0);
}

static void exec_enum(Ctx *T, Node *n, Env *env) {
    Class *e = class_new(n->name);
    int i;
    int64_t next_val = 0;
    e->decl = n;
    e->env = env;
    e->flags = CLS_ENUM;
    for (i = 0; i < n->l1.n; i++) {
        Node *v = n->l1.items[i];
        Class *vc = class_new(v->name);
        Value vv;
        vc->flags = CLS_VARIANT;
        vc->enum_of = e;
        vc->parent = NULL;
        vc->nvariant_fields = v->l1.n;
        vc->env = env;
        if (v->l1.n == 0) {
            Inst *in = (Inst *)gc_alloc(sizeof(Inst), GC_SCAN);
            in->cls = vc;
            inst_set(in, S_variant, v->name->str);
            if (v->a) {
                Value ev = eval(T, v->a, env);
                CHECKV(T);
                inst_set(in, sym_c("ordinal"), ev);
                if (ev.t == T_INT) next_val = ev.u.i + 1;
            } else inst_set(in, sym_c("ordinal"), v_int(next_val++));
            vv = v_obj(T_INST, in);
        } else vv = v_obj(T_CLASS, vc);
        class_add_static(e, v->name, vv);
        /* unit/tuple variants are also visible unqualified, like the original implementation */
        if (!env_find_local(env, v->name)) env_define(env, v->name, vv, 0);
    }
    for (i = 0; i < n->l2.n; i++) {
        Node *m = n->l2.items[i];
        class_add_method(e, m->name, mk_func(m, env, m->name, e));
    }
    /* variants share the enum's methods */
    for (i = 0; i < e->nstatics; i++) {
        Value vv = e->statics[i].v;
        Class *vc = vv.t == T_CLASS ? AS_CLASS(vv) : AS_INST(vv)->cls;
        vc->parent = NULL;
        vc->methods = e->methods; vc->nmethods = e->nmethods; vc->capm = e->nmethods;
    }
    env_define(env, n->name, v_obj(T_CLASS, e), 0);
}

static void exec_impl(Ctx *T, Node *n, Env *env) {
    Slot *s = env_find(env, n->name);
    Class *c;
    int i;
    if (!s || s->v.t != T_CLASS) { AT(T, n); rt_error_kind(T, "name", "cannot implement methods for undefined type '%s'", n->name->name); return; }
    c = AS_CLASS(s->v);
    for (i = 0; i < n->l2.n; i++) {
        Node *m = n->l2.items[i];
        class_add_method(c, m->name, mk_func(m, env, m->name, c));
    }
    if (c->flags & CLS_ENUM) {
        for (i = 0; i < c->nstatics; i++) {
            Value vv = c->statics[i].v;
            Class *vc = vv.t == T_CLASS ? AS_CLASS(vv) : AS_INST(vv)->cls;
            vc->methods = c->methods; vc->nmethods = c->nmethods; vc->capm = c->nmethods;
        }
    }
    /* interface default methods */
    if (n->str) {
        Slot *is = env_find(env, sym_c(n->str));
        if (is && is->v.t == T_CLASS) {
            Class *ic = AS_CLASS(is->v);
            for (i = 0; i < ic->nmethods; i++) {
                Value fv = ic->methods[i].v;
                if (fv.t == T_FUNC && (AS_FUNC(fv)->decl->flags & NF_HASBODY) && !class_find_method(c, ic->methods[i].name))
                    class_add_method(c, ic->methods[i].name, mk_func(AS_FUNC(fv)->decl, env, ic->methods[i].name, c));
            }
        }
    }
}

/* ═══════════════════════════ attributes ═══════════════════════════════ */
Value get_attr(Ctx *T, Value obj, Sym *name) {
    switch (obj.t) {
    case T_INST: {
        Inst *in = AS_INST(obj);
        Slot *f = inst_field(in, name);
        Value *m;
        if (f) return f->v;
        m = class_find_method(in->cls, name);
        if (m) return mk_bound(*m, obj);
        if (in->mailbox && name == S_send) break;
        break;
    }
    case T_CLASS: {
        Class *c = AS_CLASS(obj);
        Value *m = class_find_static(c, name);
        if (m) return *m;
        m = class_find_method(c, name);
        if (m) return *m;
        if (name == S_name) return c->name->str;
        if (name == S_new) return obj;
        break;
    }
    case T_MODULE: {
        Module *m = AS_MODULE(obj);
        Slot *s = env_find_local(m->env, name);
        if (s) return s->v;
        return rt_error_kind(T, "name", "module '%s' has no member '%s'", m->name->name, name->name);
    }
    case T_NATIVE: {
        Native *n = AS_NATIVE(obj);
        int found = 0;
        if (n->type->getattr) {
            Value r = n->type->getattr(T, obj, name, &found);
            if (found || T->sig) return r;
        }
        {
            int h = 0;
            Value r = ffi_getattr(T, obj, name, &h);
            if (h) return r;
        }
        return rt_error_kind(T, "name", "%s has no attribute '%s'", n->type->name, name->name);
    }
    case T_SOME: case T_OK: case T_ERR:
        if (name == S_value) return AS_BOX(obj)->v;
        break;
    case T_MAP: {
        Value out;
        if (map_get(NULL, obj, name->str, &out)) return out;
        break;
    }
    case T_DUAL:
        if (name == S_value || !strcmp(name->name, "val")) return v_float(AS_DUAL(obj)->val);
        if (!strcmp(name->name, "deriv")) return v_float(AS_DUAL(obj)->deriv);
        break;
    default: break;
    }
    {
        /* method value on builtin types: return a bound builtin */
        int found = 0;
        Value r;
        Args a;
        memset(&a, 0, sizeof a);
        a.argc = -1;   /* probe: returns the bound method instead of calling it */
        r = builtin_method(T, obj, name, &a, &found);
        if (found || T->sig) return r;
    }
    if (obj.t == T_INST)
        return rt_error_kind(T, "name", "'%s' has no field or method '%s'", AS_INST(obj)->cls->name->name, name->name);
    if (obj.t == T_CLASS)
        return rt_error_kind(T, "name", "%s '%s' has no member '%s'", (AS_CLASS(obj)->flags & CLS_ENUM) ? "enum" : "class",
                             AS_CLASS(obj)->name->name, name->name);
    if (obj.t == T_NONE) return rt_error_kind(T, "type", "cannot read '%s' of none (use ?. for optional access)", name->name);
    return rt_error_kind(T, "name", "%s has no attribute '%s'", type_name(obj), name->name);
}

int set_attr(Ctx *T, Value obj, Sym *name, Value v) {
    if (obj.t == T_INST) { inst_set(AS_INST(obj), name, v); return 0; }
    if (obj.t == T_MAP) return map_set(T, obj, name->str, v);
    if (obj.t == T_MODULE) { env_define(AS_MODULE(obj)->env, name, v, 0); return 0; }
    if (obj.t == T_CLASS) { class_add_static(AS_CLASS(obj), name, v); return 0; }
    if (obj.t == T_NATIVE) { if (ffi_setattr(T, obj, name, v) == 0) return 0; if (T->sig) return -1; }
    rt_error_kind(T, "type", "cannot set attribute '%s' on %s", name->name, type_name(obj));
    return -1;
}

/* ═══════════════════════════ indexing ═════════════════════════════════ */
static int norm_index(Ctx *T, int64_t idx, int64_t len, int64_t *out) {
    int64_t i = idx < 0 ? idx + len : idx;
    if (i < 0 || i >= len) {
        rt_error_kind(T, "index", "index %lld out of bounds (length %lld)", (long long)idx, (long long)len);
        return -1;
    }
    *out = i;
    return 0;
}

static int64_t utf8_offset(Str *s, int64_t cp) {
    int64_t i = 0, c = 0;
    if (str_cplen(s) == s->len) return cp;
    while (i < s->len && c < cp) {
        i++;
        while (i < s->len && ((unsigned char)s->data[i] & 0xC0) == 0x80) i++;
        c++;
    }
    return i;
}

static Value str_char_at(Str *s, int64_t cp) {
    int64_t a = utf8_offset(s, cp), b = a + 1;
    while (b < s->len && ((unsigned char)s->data[b] & 0xC0) == 0x80) b++;
    return str_new(s->data + a, (size_t)(b - a));
}

Value index_get(Ctx *T, Value obj, Value idx) {
    int64_t i;
    switch (obj.t) {
    case T_LIST: case T_TUPLE: {
        Value *items = obj.t == T_LIST ? AS_LIST(obj)->items : AS_TUPLE(obj)->items;
        int64_t n = obj.t == T_LIST ? AS_LIST(obj)->len : AS_TUPLE(obj)->len;
        if (idx.t != T_INT && idx.t != T_BOOL) {
            if (idx.t == T_RANGE) {
                Range *r = AS_RANGE(idx);
                int64_t a = r->start, b = r->inclusive ? r->end + 1 : r->end, k;
                Value out;
                if (a < 0) a += n;
                if (b < 0) b += n;
                if (a < 0) a = 0;
                if (b > n) b = n;
                out = list_new(b > a ? b - a : 0);
                for (k = a; k < b; k++) list_push(out, items[k]);
                return out;
            }
            return rt_error_kind(T, "type", "list index must be an int, not %s", type_name(idx));
        }
        if (norm_index(T, idx.u.i, n, &i) < 0) return NONEV;
        return items[i];
    }
    case T_STR: {
        Str *s = AS_STR(obj);
        if (idx.t == T_INT) {
            if (norm_index(T, idx.u.i, str_cplen(s), &i) < 0) return NONEV;
            return str_char_at(s, i);
        }
        if (idx.t == T_RANGE) {
            Range *r = AS_RANGE(idx);
            int64_t n = str_cplen(s), a = r->start, b = r->inclusive ? r->end + 1 : r->end, oa, ob;
            if (a < 0) a += n;
            if (b < 0) b += n;
            if (a < 0) a = 0;
            if (b > n) b = n;
            if (b < a) b = a;
            oa = utf8_offset(s, a);
            ob = utf8_offset(s, b);
            return str_new(s->data + oa, (size_t)(ob - oa));
        }
        return rt_error_kind(T, "type", "string index must be an int, not %s", type_name(idx));
    }
    case T_MAP: {
        Value out;
        if (map_get(T, obj, idx, &out)) return out;
        return NONEV;
    }
    case T_RANGE: {
        Range *r = AS_RANGE(obj);
        if (idx.t != T_INT) return rt_error_kind(T, "type", "range index must be an int");
        if (norm_index(T, idx.u.i, range_len(r), &i) < 0) return NONEV;
        return v_int(range_at(r, i));
    }
    case T_TENSOR: {
        Tensor *t = AS_TENSOR(obj);
        if (idx.t != T_INT) return rt_error_kind(T, "type", "tensor index must be an int");
        if (t->ndim <= 1) {
            if (norm_index(T, idx.u.i, t->size, &i) < 0) return NONEV;
            return v_float(t->data[i]);
        } else {
            int64_t row = t->size / t->shape[0];
            Value sub;
            if (norm_index(T, idx.u.i, t->shape[0], &i) < 0) return NONEV;
            sub = tensor_new(t->ndim - 1, t->shape + 1);
            memcpy(AS_TENSOR(sub)->data, t->data + i * row, sizeof(double) * (size_t)row);
            return sub;
        }
    }
    case T_INST: {
        Value *m = class_find_method(AS_INST(obj)->cls, sym_c("operator[]"));
        if (m) return call_func(T, AS_FUNC(*m), &(Args){1, &idx, 0, NULL, NULL}, obj);
        break;
    }
    case T_NATIVE: {
        int h = 0;
        Value r = ffi_index(T, obj, idx, &h);
        if (h) return r;
        break;
    }
    case T_NONE:
        return rt_error_kind(T, "type", "cannot index none (use ?[ ] for optional access)");
    default: break;
    }
    return rt_error_kind(T, "type", "cannot index a value of type %s", type_name(obj));
}

static int index_set(Ctx *T, Value obj, Value idx, Value v) {
    int64_t i;
    if (obj.t == T_LIST) {
        if (idx.t != T_INT) { rt_error_kind(T, "type", "list index must be an int, not %s", type_name(idx)); return -1; }
        if (norm_index(T, idx.u.i, AS_LIST(obj)->len, &i) < 0) return -1;
        AS_LIST(obj)->items[i] = v;
        return 0;
    }
    if (obj.t == T_MAP) return map_set(T, obj, idx, v);
    if (obj.t == T_TENSOR && idx.t == T_INT && AS_TENSOR(obj)->ndim <= 1) {
        if (norm_index(T, idx.u.i, AS_TENSOR(obj)->size, &i) < 0) return -1;
        AS_TENSOR(obj)->data[i] = num_f(v);
        return 0;
    }
    if (obj.t == T_INST) {
        Value *m = class_find_method(AS_INST(obj)->cls, sym_c("operator[]="));
        if (m) { Value av[2]; av[0] = idx; av[1] = v; call_func(T, AS_FUNC(*m), &(Args){2, av, 0, NULL, NULL}, obj); return T->sig ? -1 : 0; }
    }
    if (obj.t == T_NATIVE && ffi_setindex(T, obj, idx, v) == 0) return 0;
    if (T->sig) return -1;
    if (obj.t == T_STR || obj.t == T_TUPLE) { rt_error_kind(T, "type", "%s values are immutable", type_name(obj)); return -1; }
    rt_error_kind(T, "type", "cannot assign into a value of type %s", type_name(obj));
    return -1;
}

static int slice_bounds(int64_t n, Value vs, Value ve, Value vst, int64_t *start, int64_t *end, int64_t *step) {
    int64_t st = vst.t == T_INT ? vst.u.i : 1, a, b;
    if (st == 0) return -1;
    if (st > 0) {
        a = vs.t == T_INT ? vs.u.i : 0;
        b = ve.t == T_INT ? ve.u.i : n;
        if (a < 0) a += n;
        if (b < 0) b += n;
        if (a < 0) a = 0;
        if (a > n) a = n;
        if (b < 0) b = 0;
        if (b > n) b = n;
    } else {
        a = vs.t == T_INT ? vs.u.i : n - 1;
        b = ve.t == T_INT ? ve.u.i : -n - 1;
        if (a < 0) a += n;
        if (b < 0) b += n;
        if (a >= n) a = n - 1;
        if (a < -1) a = -1;
        if (b < -1) b = -1;
        if (b >= n) b = n - 1;
    }
    *start = a; *end = b; *step = st;
    return 0;
}

static Value do_slice(Ctx *T, Value obj, Value vs, Value ve, Value vst) {
    int64_t a, b, st, i;
    if ((vs.t != T_NONE && vs.t != T_INT) || (ve.t != T_NONE && ve.t != T_INT) || (vst.t != T_NONE && vst.t != T_INT))
        return rt_error_kind(T, "type", "slice bounds must be integers");
    if (obj.t == T_LIST || obj.t == T_TUPLE) {
        Value *items = obj.t == T_LIST ? AS_LIST(obj)->items : AS_TUPLE(obj)->items;
        int64_t n = obj.t == T_LIST ? AS_LIST(obj)->len : AS_TUPLE(obj)->len;
        Value out;
        if (slice_bounds(n, vs, ve, vst, &a, &b, &st) < 0) return rt_error_kind(T, "value", "slice step cannot be zero");
        out = list_new(8);
        if (st > 0) for (i = a; i < b; i += st) list_push(out, items[i]);
        else for (i = a; i > b; i += st) list_push(out, items[i]);
        if (obj.t == T_TUPLE) return tuple_from(AS_LIST(out)->items, AS_LIST(out)->len);
        return out;
    }
    if (obj.t == T_STR) {
        Str *s = AS_STR(obj);
        int64_t n = str_cplen(s);
        if (slice_bounds(n, vs, ve, vst, &a, &b, &st) < 0) return rt_error_kind(T, "value", "slice step cannot be zero");
        if (st == 1) {
            int64_t oa, ob;
            if (b < a) b = a;
            oa = utf8_offset(s, a);
            ob = utf8_offset(s, b);
            return str_new(s->data + oa, (size_t)(ob - oa));
        } else {
            SB sb;
            sb_init(&sb);
            if (st > 0) for (i = a; i < b; i += st) { Value c = str_char_at(s, i); sb_put(&sb, AS_STR(c)->data, (size_t)AS_STR(c)->len); }
            else for (i = a; i > b; i += st) { Value c = str_char_at(s, i); sb_put(&sb, AS_STR(c)->data, (size_t)AS_STR(c)->len); }
            return str_from_sb(&sb);
        }
    }
    if (obj.t == T_TENSOR) {
        Tensor *t = AS_TENSOR(obj);
        Value out;
        int64_t k = 0, shp[1];
        if (slice_bounds(t->size, vs, ve, vst, &a, &b, &st) < 0) return rt_error_kind(T, "value", "slice step cannot be zero");
        shp[0] = st > 0 ? (b > a ? (b - a + st - 1) / st : 0) : (a > b ? (a - b + (-st) - 1) / (-st) : 0);
        out = tensor_new(1, shp);
        if (st > 0) for (i = a; i < b; i += st) AS_TENSOR(out)->data[k++] = t->data[i];
        else for (i = a; i > b; i += st) AS_TENSOR(out)->data[k++] = t->data[i];
        return out;
    }
    if (obj.t == T_RANGE) return do_slice(T, iter_to_list(T, obj), vs, ve, vst);
    if (obj.t == T_NATIVE) {
        int h = 0;
        Value lst = ffi_iter_list(T, obj, &h);
        if (h && !T->sig) return do_slice(T, lst, vs, ve, vst);
    }
    return rt_error_kind(T, "type", "cannot slice a value of type %s", type_name(obj));
}

/* ═══════════════════════════ operators ════════════════════════════════ */
static const char *op_method_name(int op) {
    switch (op) {
    case TK_PLUS: return "operator+"; case TK_MINUS: return "operator-"; case TK_STAR: return "operator*";
    case TK_SLASH: return "operator/"; case TK_PERCENT: return "operator%"; case TK_STARSTAR: return "operator**";
    case TK_EQEQ: return "operator=="; case TK_BANGEQ: return "operator!="; case TK_LT: return "operator<";
    case TK_GT: return "operator>"; case TK_LTEQ: return "operator<="; case TK_GTEQ: return "operator>=";
    default: return NULL;
    }
}

static int add_overflow(int64_t a, int64_t b, int64_t *r) {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) return 1;
    *r = a + b;
    return 0;
}
static int sub_overflow(int64_t a, int64_t b, int64_t *r) {
    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) return 1;
    *r = a - b;
    return 0;
}
static int mul_overflow(int64_t a, int64_t b, int64_t *r) {
    if (a == 0 || b == 0) { *r = 0; return 0; }
    if (a == -1) { if (b == INT64_MIN) return 1; *r = -b; return 0; }
    if (b == -1) { if (a == INT64_MIN) return 1; *r = -a; return 0; }
    if (a > 0 ? (b > 0 ? a > INT64_MAX / b : b < INT64_MIN / a) : (b > 0 ? a < INT64_MIN / b : a < INT64_MAX / b)) return 1;
    *r = a * b;
    return 0;
}

static Value int_pow(Ctx *T, int64_t base, int64_t e) {
    int64_t r = 1;
    if (e < 0) return v_float(pow((double)base, (double)e));
    while (e) {
        if (e & 1) { if (mul_overflow(r, base, &r)) return rt_error_kind(T, "value", "integer overflow in ** (use floats for large powers)"); }
        e >>= 1;
        if (e && mul_overflow(base, base, &base)) return rt_error_kind(T, "value", "integer overflow in ** (use floats for large powers)");
    }
    return v_int(r);
}

static Value seq_concat(Value a, Value b) {
    Value *ia, *ib;
    int64_t na, nb, i;
    Value out;
    ia = a.t == T_LIST ? AS_LIST(a)->items : AS_TUPLE(a)->items;
    na = a.t == T_LIST ? AS_LIST(a)->len : AS_TUPLE(a)->len;
    ib = b.t == T_LIST ? AS_LIST(b)->items : AS_TUPLE(b)->items;
    nb = b.t == T_LIST ? AS_LIST(b)->len : AS_TUPLE(b)->len;
    out = list_new(na + nb);
    for (i = 0; i < na; i++) list_push(out, ia[i]);
    for (i = 0; i < nb; i++) list_push(out, ib[i]);
    if (a.t == T_TUPLE && b.t == T_TUPLE) return tuple_from(AS_LIST(out)->items, AS_LIST(out)->len);
    return out;
}

static Value seq_repeat(Ctx *T, Value s, int64_t n) {
    int64_t i;
    if (n < 0) n = 0;
    if (s.t == T_STR) {
        Str *st = AS_STR(s);
        SB sb;
        if ((double)st->len * (double)n > 1e9) return rt_error_kind(T, "limit", "string repetition too large");
        sb_init(&sb);
        for (i = 0; i < n; i++) sb_put(&sb, st->data, (size_t)st->len);
        return str_from_sb(&sb);
    } else {
        Value out = list_new(4);
        Value *items = s.t == T_LIST ? AS_LIST(s)->items : AS_TUPLE(s)->items;
        int64_t len = s.t == T_LIST ? AS_LIST(s)->len : AS_TUPLE(s)->len, k;
        if ((double)len * (double)n > 1e8) return rt_error_kind(T, "limit", "list repetition too large");
        for (i = 0; i < n; i++) for (k = 0; k < len; k++) list_push(out, items[k]);
        return out;
    }
}

static int contains(Ctx *T, Value hay, Value needle) {
    int64_t i;
    switch (hay.t) {
    case T_LIST: for (i = 0; i < AS_LIST(hay)->len; i++) if (value_equal(AS_LIST(hay)->items[i], needle)) return 1; return 0;
    case T_TUPLE: for (i = 0; i < AS_TUPLE(hay)->len; i++) if (value_equal(AS_TUPLE(hay)->items[i], needle)) return 1; return 0;
    case T_MAP: { int ok; value_hash(needle, &ok); if (!ok) return 0; return map_get(T, hay, needle, NULL); }
    case T_STR: {
        Str *h = AS_STR(hay), *n;
        if (needle.t != T_STR) { rt_error_kind(T, "type", "'in <str>' requires a str on the left, not %s", type_name(needle)); return 0; }
        n = AS_STR(needle);
        if (n->len == 0) return 1;
        for (i = 0; i + n->len <= h->len; i++) if (!memcmp(h->data + i, n->data, (size_t)n->len)) return 1;
        return 0;
    }
    case T_RANGE: {
        Range *r = AS_RANGE(hay);
        int64_t x;
        if (!IS_NUM(needle)) return 0;
        if (needle.t == T_FLOAT && needle.u.f != floor(needle.u.f)) return 0;
        x = num_i(needle);
        if (r->step > 0) {
            if (x < r->start || (r->inclusive ? x > r->end : x >= r->end)) return 0;
        } else {
            if (x > r->start || (r->inclusive ? x < r->end : x <= r->end)) return 0;
        }
        return (x - r->start) % r->step == 0;
    }
    case T_TENSOR: for (i = 0; i < AS_TENSOR(hay)->size; i++) if (AS_TENSOR(hay)->data[i] == num_f(needle)) return 1; return 0;
    case T_NATIVE: {
        int h = 0;
        Value l = ffi_iter_list(T, hay, &h);
        if (h && !T->sig) return contains(T, l, needle);
        break;
    }
    default: break;
    }
    rt_error_kind(T, "type", "'in' is not supported for %s", type_name(hay));
    return 0;
}

Value binop(Ctx *T, int op, Value a, Value b) {
    /* operator overloading */
    if (a.t == T_INST || b.t == T_INST) {
        const char *mn = op_method_name(op);
        if (mn && a.t == T_INST) {
            Value *m = class_find_method(AS_INST(a)->cls, sym_c(mn));
            if (m) return call_func(T, AS_FUNC(*m), &(Args){1, &b, 0, NULL, NULL}, a);
            if (op == TK_BANGEQ) {
                m = class_find_method(AS_INST(a)->cls, sym_c("operator=="));
                if (m) { Value r = call_func(T, AS_FUNC(*m), &(Args){1, &b, 0, NULL, NULL}, a); CHECK(T); return v_bool(!truthy(r)); }
            }
            if (op == TK_GT || op == TK_LTEQ || op == TK_GTEQ) {
                m = class_find_method(AS_INST(a)->cls, sym_c("operator<"));
                if (m) {
                    Value r;
                    if (op == TK_GT) { r = call_func(T, AS_FUNC(*m), &(Args){1, &a, 0, NULL, NULL}, b); CHECK(T); return v_bool(truthy(r)); }
                    r = call_func(T, AS_FUNC(*m), &(Args){1, op == TK_LTEQ ? &a : &b, 0, NULL, NULL}, op == TK_LTEQ ? b : a);
                    CHECK(T);
                    return v_bool(!truthy(r));
                }
            }
        }
    }
    if (a.t == T_TENSOR || b.t == T_TENSOR || a.t == T_DUAL || b.t == T_DUAL) {
        int handled = 0;
        Value r = tensor_binop(T, op, a, b, &handled);
        if (handled || T->sig) return r;
    }
    if (a.t == T_NATIVE || b.t == T_NATIVE) {
        int handled = 0;
        Value r = ffi_binop(T, op, a, b, &handled);
        if (handled || T->sig) return r;
    }
    switch (op) {
    case TK_EQEQ: return v_bool(value_equal(a, b));
    case TK_BANGEQ: return v_bool(!value_equal(a, b));
    case TK_LT: case TK_GT: case TK_LTEQ: case TK_GTEQ: {
        int ok, c = value_compare(T, a, b, &ok);
        if (!ok) return NONEV;
        if (ok == 2) return v_bool(0);
        return v_bool(op == TK_LT ? c < 0 : op == TK_GT ? c > 0 : op == TK_LTEQ ? c <= 0 : c >= 0);
    }
    case TK_CHANOP:
        if (a.t == T_CHAN) {
            extern int chan_send(Ctx *T, Chan *c, Value v);
            chan_send(T, AS_CHAN(a), b);
            return NONEV;
        }
        return rt_error_kind(T, "type", "'<-' sends to a channel, but the left side is %s", type_name(a));
    default: break;
    }
    if (op == TK_PLUS) {
        if (a.t == T_STR && b.t == T_STR) {
            Str *x = AS_STR(a), *y = AS_STR(b);
            Str *r = (Str *)gc_alloc(sizeof(Str) + (size_t)(x->len + y->len), GC_ATOMIC);
            r->len = x->len + y->len;
            r->cplen = -1;
            memcpy(r->data, x->data, (size_t)x->len);
            memcpy(r->data + x->len, y->data, (size_t)y->len);
            r->data[r->len] = 0;
            return v_obj(T_STR, r);
        }
        if (a.t == T_STR || b.t == T_STR) {
            SB sb;
            sb_init(&sb);
            value_str(T, a, &sb);
            value_str(T, b, &sb);
            return str_from_sb(&sb);
        }
        if ((a.t == T_LIST || a.t == T_TUPLE) && (b.t == T_LIST || b.t == T_TUPLE)) return seq_concat(a, b);
        if (a.t == T_MAP && b.t == T_MAP) {
            Value out = map_new(), k, v;
            int64_t pos = 0;
            while (map_iter(a, &pos, &k, &v)) map_set(T, out, k, v);
            pos = 0;
            while (map_iter(b, &pos, &k, &v)) map_set(T, out, k, v);
            return out;
        }
    }
    if (op == TK_STAR) {
        if ((a.t == T_STR || a.t == T_LIST || a.t == T_TUPLE) && (b.t == T_INT || b.t == T_BOOL)) return seq_repeat(T, a, b.u.i);
        if ((b.t == T_STR || b.t == T_LIST || b.t == T_TUPLE) && (a.t == T_INT || a.t == T_BOOL)) return seq_repeat(T, b, a.u.i);
    }
    if (!IS_NUM(a) || !IS_NUM(b)) {
        if (a.t == T_NONE || b.t == T_NONE)
            return rt_error_kind(T, "type", "unsupported operand types for %s: %s and %s (a value is none)", tok_op_str(op), type_name(a), type_name(b));
        return rt_error_kind(T, "type", "unsupported operand types for %s: %s and %s", tok_op_str(op), type_name(a), type_name(b));
    }
    if (a.t != T_FLOAT && b.t != T_FLOAT) {
        int64_t x = a.u.i, y = b.u.i, r;
        switch (op) {
        case TK_PLUS: if (add_overflow(x, y, &r)) return rt_error_kind(T, "value", "integer overflow in +"); return v_int(r);
        case TK_MINUS: if (sub_overflow(x, y, &r)) return rt_error_kind(T, "value", "integer overflow in -"); return v_int(r);
        case TK_STAR: if (mul_overflow(x, y, &r)) return rt_error_kind(T, "value", "integer overflow in *"); return v_int(r);
        case TK_SLASH:
            if (y == 0) return rt_panic(T, "division by zero");
            if (x == INT64_MIN && y == -1) return rt_error_kind(T, "value", "integer overflow in /");
            r = x / y;
            if ((x % y != 0) && ((x < 0) != (y < 0))) r--;
            return v_int(r);
        case TK_PERCENT:
            if (y == 0) return rt_panic(T, "modulo by zero");
            if (y == -1) return v_int(0);
            r = x % y;
            if (r != 0 && ((r < 0) != (y < 0))) r += y;
            return v_int(r);
        case TK_STARSTAR: return int_pow(T, x, y);
        case TK_AMP: return v_int(x & y);
        case TK_PIPE: return v_int(x | y);
        case TK_CARET: return v_int(x ^ y);
        case TK_LSHIFT: if (y < 0 || y > 63) return rt_error_kind(T, "value", "shift count %lld out of range", (long long)y); return v_int((int64_t)((uint64_t)x << y));
        case TK_RSHIFT: if (y < 0) return rt_error_kind(T, "value", "negative shift count"); return v_int(y > 63 ? (x < 0 ? -1 : 0) : x >> y);
        default: break;
        }
    } else {
        double x = num_f(a), y = num_f(b);
        switch (op) {
        case TK_PLUS: return v_float(x + y);
        case TK_MINUS: return v_float(x - y);
        case TK_STAR: return v_float(x * y);
        case TK_SLASH: if (y == 0) return rt_panic(T, "division by zero"); return v_float(x / y);
        case TK_PERCENT: {
            double r;
            if (y == 0) return rt_panic(T, "modulo by zero");
            r = fmod(x, y);
            if (r != 0 && ((r < 0) != (y < 0))) r += y;
            return v_float(r);
        }
        case TK_STARSTAR: return v_float(pow(x, y));
        default:
            return rt_error_kind(T, "type", "operator %s needs integers, got %s and %s", tok_op_str(op), type_name(a), type_name(b));
        }
    }
    return rt_error(T, "unknown operator %s", tok_op_str(op));
}

static Value unary(Ctx *T, int op, Value v) {
    if (op == TK_BANG) return v_bool(!truthy(v));
    if (op == TK_MINUS) {
        if (v.t == T_INT || v.t == T_BOOL) {
            if (v.u.i == INT64_MIN) return rt_error_kind(T, "value", "integer overflow in unary -");
            return v_int(-v.u.i);
        }
        if (v.t == T_FLOAT) return v_float(-v.u.f);
        if (v.t == T_TENSOR || v.t == T_DUAL) return binop(T, TK_STAR, v, v_float(-1.0));
        if (v.t == T_INST) {
            Value *m = class_find_method(AS_INST(v)->cls, sym_c("operator-"));
            if (m && AS_FUNC(*m)->decl->l1.n <= 1) return call_func(T, AS_FUNC(*m), &(Args){0, NULL, 0, NULL, NULL}, v);
        }
        if (v.t == T_NATIVE) { int h = 0; Value r = ffi_binop(T, TK_STAR, v, v_int(-1), &h); if (h) return r; }
        return rt_error_kind(T, "type", "bad operand type for unary -: %s", type_name(v));
    }
    if (op == TK_TILDE) {
        if (v.t == T_INT || v.t == T_BOOL) return v_int(~v.u.i);
        return rt_error_kind(T, "type", "bad operand type for ~: %s", type_name(v));
    }
    return rt_error(T, "unknown unary operator");
}

/* ── casts / type tests ── */
static int parse_int_auto(const char *s, int64_t *out, int base) {
    char *e;
    long long v;
    const char *p = s;
    char buf[128];
    size_t bl = 0;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    for (; *p && bl < sizeof buf - 1; p++) if (*p != '_') buf[bl++] = *p;
    while (bl && (buf[bl - 1] == ' ' || buf[bl - 1] == '\t' || buf[bl - 1] == '\n' || buf[bl - 1] == '\r')) bl--;
    buf[bl] = 0;
    if (!bl) return -1;
    errno = 0;
    if (base == 0) {
        const char *q = buf + (buf[0] == '-' || buf[0] == '+');
        if (q[0] == '0' && (q[1] == 'b' || q[1] == 'B')) {
            int neg = buf[0] == '-';
            v = strtoll(q + 2, &e, 2);
            if (neg) v = -v;
        } else if (q[0] == '0' && (q[1] == 'o' || q[1] == 'O')) {
            int neg = buf[0] == '-';
            v = strtoll(q + 2, &e, 8);
            if (neg) v = -v;
        } else if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) v = strtoll(buf, &e, 16);
        else v = strtoll(buf, &e, 10);
    } else v = strtoll(buf, &e, base);
    if (*e || errno == ERANGE) return -1;
    *out = (int64_t)v;
    return 0;
}
int wk_parse_int(const char *s, int64_t *out, int base) { return parse_int_auto(s, out, base); }
int wk_parse_float(const char *s, double *out) {
    char *e;
    const char *p = s;
    char buf[256];
    size_t bl = 0;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    for (; *p && bl < sizeof buf - 1; p++) if (*p != '_') buf[bl++] = *p;
    while (bl && (buf[bl - 1] == ' ' || buf[bl - 1] == '\t' || buf[bl - 1] == '\n' || buf[bl - 1] == '\r')) bl--;
    buf[bl] = 0;
    if (!bl) return -1;
    *out = strtod(buf, &e);
    if (*e) return -1;
    return 0;
}

static Value cast_value(Ctx *T, Value v, Sym *to) {
    const char *t = to->name;
    if (!strcmp(t, "int") || !strcmp(t, "i8") || !strcmp(t, "i16") || !strcmp(t, "i32") || !strcmp(t, "i64") ||
        !strcmp(t, "u8") || !strcmp(t, "u16") || !strcmp(t, "u32") || !strcmp(t, "u64") || !strcmp(t, "usize") || !strcmp(t, "isize")) {
        int64_t r;
        if (v.t == T_INT || v.t == T_BOOL) r = v.u.i;
        else if (v.t == T_FLOAT) {
            if (v.u.f != v.u.f || v.u.f >= 9.2233720368547758e18 || v.u.f <= -9.2233720368547758e18)
                return rt_error_kind(T, "value", "cannot convert float %g to int", v.u.f);
            r = (int64_t)v.u.f;
        } else if (v.t == T_STR) {
            if (parse_int_auto(AS_STR(v)->data, &r, 0) < 0) {
                double d;
                if (wk_parse_float(AS_STR(v)->data, &d) == 0 && d == floor(d) && fabs(d) < 9.2e18) r = (int64_t)d;
                else return rt_error_kind(T, "value", "cannot convert \"%.60s\" to int", AS_STR(v)->data);
            }
        } else if (v.t == T_DUAL) r = (int64_t)AS_DUAL(v)->val;
        else return rt_error_kind(T, "type", "cannot convert %s to int", type_name(v));
        if (!strcmp(t, "u8")) r &= 0xFF;
        else if (!strcmp(t, "i8")) r = (int8_t)r;
        else if (!strcmp(t, "u16")) r &= 0xFFFF;
        else if (!strcmp(t, "i16")) r = (int16_t)r;
        else if (!strcmp(t, "u32")) r &= 0xFFFFFFFFLL;
        else if (!strcmp(t, "i32")) r = (int32_t)r;
        return v_int(r);
    }
    if (!strcmp(t, "float") || !strcmp(t, "f32") || !strcmp(t, "f64")) {
        double d;
        if (IS_NUM(v)) d = num_f(v);
        else if (v.t == T_DUAL) d = AS_DUAL(v)->val;
        else if (v.t == T_STR) { if (wk_parse_float(AS_STR(v)->data, &d) < 0) return rt_error_kind(T, "value", "cannot convert \"%.60s\" to float", AS_STR(v)->data); }
        else return rt_error_kind(T, "type", "cannot convert %s to float", type_name(v));
        if (!strcmp(t, "f32")) d = (double)(float)d;
        return v_float(d);
    }
    if (!strcmp(t, "str") || !strcmp(t, "string")) return to_str(T, v);
    if (!strcmp(t, "bool")) return v_bool(truthy(v));
    if (!strcmp(t, "byte")) {
        if (v.t == T_STR) return v_int(AS_STR(v)->len ? (unsigned char)AS_STR(v)->data[0] : 0);
        return v_int(num_i(v) & 0xFF);
    }
    if (!strcmp(t, "list") || !strcmp(t, "array")) return iter_to_list(T, v);
    if (!strcmp(t, "any") || !strcmp(t, "Self")) return v;
    return rt_error_kind(T, "type", "unknown cast target type '%s'", t);
}

static int is_type(Ctx *T, Value v, TypeAnn *ty, Env *env) {
    const char *t = ty->name->name;
    if (ty->array) return v.t == T_LIST;
    if (ty->nullable && v.t == T_NONE) return 1;
    if (!strcmp(t, "int") || !strcmp(t, "i64") || !strcmp(t, "i32")) return v.t == T_INT;
    if (!strcmp(t, "float") || !strcmp(t, "f64") || !strcmp(t, "f32")) return v.t == T_FLOAT;
    if (!strcmp(t, "num") || !strcmp(t, "number")) return v.t == T_INT || v.t == T_FLOAT;
    if (!strcmp(t, "str") || !strcmp(t, "string")) return v.t == T_STR;
    if (!strcmp(t, "bool")) return v.t == T_BOOL;
    if (!strcmp(t, "list") || !strcmp(t, "array")) return v.t == T_LIST;
    if (!strcmp(t, "map") || !strcmp(t, "Map") || !strcmp(t, "dict")) return v.t == T_MAP;
    if (!strcmp(t, "tuple")) return v.t == T_TUPLE;
    if (!strcmp(t, "none")) return v.t == T_NONE;
    if (!strcmp(t, "fn")) return v.t == T_FUNC || v.t == T_BUILTIN || v.t == T_BOUND;
    if (!strcmp(t, "range")) return v.t == T_RANGE;
    if (!strcmp(t, "tensor")) return v.t == T_TENSOR;
    if (!strcmp(t, "chan")) return v.t == T_CHAN;
    if (!strcmp(t, "some") || !strcmp(t, "Some")) return v.t == T_SOME;
    if (!strcmp(t, "Option")) return v.t == T_SOME || v.t == T_NONE;
    if (!strcmp(t, "ok") || !strcmp(t, "Ok")) return v.t == T_OK;
    if (!strcmp(t, "err") || !strcmp(t, "Err")) return v.t == T_ERR;
    if (!strcmp(t, "Result")) return v.t == T_OK || v.t == T_ERR;
    if (!strcmp(t, "any")) return 1;
    {
        Slot *s = env_find(env, ty->name);
        if (s && s->v.t == T_CLASS && v.t == T_INST) {
            Class *want = AS_CLASS(s->v), *have = AS_INST(v)->cls;
            if (class_is_sub(have, want)) return 1;
            if (have->enum_of == want) return 1;
            if (want->flags & CLS_INTERFACE) {
                int i;
                for (i = 0; i < want->nmethods; i++) if (!class_find_method(have, want->methods[i].name)) return 0;
                return 1;
            }
            return 0;
        }
        if (s && s->v.t == T_CLASS && v.t == T_CLASS) return class_is_sub(AS_CLASS(v), AS_CLASS(s->v));
    }
    (void)T;
    return 0;
}

/* ═══════════════════════════ iteration ════════════════════════════════ */
/* materialise any iterable into a list (ranges are iterated lazily in for loops) */
Value iter_to_list(Ctx *T, Value v) {
    int64_t i;
    switch (v.t) {
    case T_LIST: return v;
    case T_TUPLE: return list_from(AS_TUPLE(v)->items, AS_TUPLE(v)->len);
    case T_RANGE: {
        Range *r = AS_RANGE(v);
        int64_t n = range_len(r);
        Value out;
        if (n > 100000000) return rt_error_kind(T, "limit", "range too large to materialise (%lld items)", (long long)n);
        out = list_new(n);
        for (i = 0; i < n; i++) AS_LIST(out)->items[i] = v_int(range_at(r, i));
        AS_LIST(out)->len = n;
        return out;
    }
    case T_STR: {
        Str *s = AS_STR(v);
        Value out = list_new(s->len);
        int64_t k = 0;
        while (k < s->len) {
            int64_t e = k + 1;
            while (e < s->len && ((unsigned char)s->data[e] & 0xC0) == 0x80) e++;
            list_push(out, str_new(s->data + k, (size_t)(e - k)));
            k = e;
        }
        return out;
    }
    case T_MAP: {
        Value out = list_new(AS_MAP(v)->len), k;
        int64_t pos = 0;
        while (map_iter(v, &pos, &k, NULL)) list_push(out, k);
        return out;
    }
    case T_TENSOR: {
        Tensor *t = AS_TENSOR(v);
        Value out;
        if (t->ndim <= 1) {
            out = list_new(t->size);
            for (i = 0; i < t->size; i++) list_push(out, v_float(t->data[i]));
        } else {
            out = list_new(t->shape[0]);
            for (i = 0; i < t->shape[0]; i++) { list_push(out, index_get(T, v, v_int(i))); CHECK(T); }
        }
        return out;
    }
    case T_SOME: { Value out = list_new(1); list_push(out, AS_BOX(v)->v); return out; }
    case T_NONE: return list_new(0);
    case T_INST: {
        Value *m = class_find_method(AS_INST(v)->cls, S_iter);
        if (!m) m = class_find_method(AS_INST(v)->cls, sym_c("toList"));
        if (m) {
            Value r = call_func(T, AS_FUNC(*m), &(Args){0, NULL, 0, NULL, NULL}, v);
            CHECK(T);
            if (r.t == T_INST) return rt_error_kind(T, "type", "iter() must return a list");
            return iter_to_list(T, r);
        }
        break;
    }
    case T_NATIVE: {
        int h = 0;
        Value r = ffi_iter_list(T, v, &h);
        if (h) return r;
        break;
    }
    default: break;
    }
    return rt_error_kind(T, "type", "value of type %s is not iterable", type_name(v));
}

/* ═══════════════════════════ pattern matching ═════════════════════════ */
static int match_pattern(Ctx *T, Node *p, Value v, Env *env);

static Value pattern_lit(Ctx *T, Node *e, Env *env) { return eval(T, e, env); }

static int variant_matches(Inst *in, Sym *name) {
    return (in->cls->flags & CLS_VARIANT) && in->cls->name == name;
}

static int match_pattern(Ctx *T, Node *p, Value v, Env *env) {
    switch (p->kind) {
    case P_WILD: return 1;
    case P_IDENT: {
        Slot *s = env_find(env, p->name);
        if (s && s->v.t == T_INST && (AS_INST(s->v)->cls->flags & CLS_VARIANT) && AS_INST(s->v)->cls->nvariant_fields == 0)
            return v.t == T_INST && AS_INST(v)->cls == AS_INST(s->v)->cls;
        if (p->flags & NF_PAREN) {
            /* qualified name like Color.Red or Shape.Circle */
            if (v.t == T_INST && variant_matches(AS_INST(v), p->name)) return 1;
            if (s) return value_equal(s->v, v);
            return 0;
        }
        env_define(env, p->name, v, 0);
        return 1;
    }
    case P_NONE: return v.t == T_NONE;
    case P_SOME: return v.t == T_SOME && match_pattern(T, p->a, AS_BOX(v)->v, env);
    case P_OK: return v.t == T_OK && match_pattern(T, p->a, AS_BOX(v)->v, env);
    case P_ERR: return v.t == T_ERR && match_pattern(T, p->a, AS_BOX(v)->v, env);
    case P_LIT: {
        Value lit = pattern_lit(T, p->a, env);
        if (T->sig) return 0;
        if (v.t == T_INST && lit.t == T_STR && (AS_INST(v)->cls->flags & CLS_VARIANT))
            return !strcmp(AS_INST(v)->cls->name->name, AS_STR(lit)->data);
        if (v.t == T_INST && AS_INST(v)->cls->flags & CLS_VARIANT && lit.t == T_INST) return value_equal(v, lit);
        return value_equal(lit, v);
    }
    case P_RANGE: {
        Value lo = pattern_lit(T, p->a, env), hi;
        int ok, c1, c2;
        if (T->sig) return 0;
        hi = pattern_lit(T, p->b, env);
        if (T->sig) return 0;
        if (!(IS_NUM(v) || v.t == T_STR)) return 0;
        if ((v.t == T_STR) != (lo.t == T_STR)) return 0;
        c1 = value_compare(NULL, lo, v, &ok);
        if (!ok) return 0;
        c2 = value_compare(NULL, v, hi, &ok);
        if (!ok) return 0;
        return c1 <= 0 && ((p->flags & NF_INCLUSIVE) ? c2 <= 0 : c2 < 0);
    }
    case P_TUPLE: {
        Value *items;
        int64_t n, i;
        if (v.t == T_LIST) { items = AS_LIST(v)->items; n = AS_LIST(v)->len; }
        else if (v.t == T_TUPLE) { items = AS_TUPLE(v)->items; n = AS_TUPLE(v)->len; }
        else return 0;
        if (n != p->l1.n) return 0;
        for (i = 0; i < n; i++) if (!match_pattern(T, p->l1.items[i], items[i], env)) return 0;
        return 1;
    }
    case P_STRUCT: {
        int i;
        if (v.t == T_MAP) {
            for (i = 0; i < p->l1.n; i++) {
                Value fv;
                if (!map_get(NULL, v, p->syms[i]->str, &fv)) return 0;
                if (!match_pattern(T, p->l1.items[i], fv, env)) return 0;
            }
            return 1;
        }
        if (v.t != T_INST) return 0;
        {
            Class *c = AS_INST(v)->cls;
            int ok = 0;
            for (; c; c = c->parent) if (c->name == p->name) ok = 1;
            if (!ok) return 0;
        }
        for (i = 0; i < p->l1.n; i++) {
            Slot *f = inst_field(AS_INST(v), p->syms[i]);
            if (!match_pattern(T, p->l1.items[i], f ? f->v : v_none(), env)) return 0;
        }
        return 1;
    }
    case P_ENUM: {
        const char *nm = p->name->name;
        Inst *in;
        Slot *val;
        if (!strcmp(nm, "Some")) return v.t == T_SOME && p->l1.n == 1 && match_pattern(T, p->l1.items[0], AS_BOX(v)->v, env);
        if (!strcmp(nm, "Ok")) return v.t == T_OK && p->l1.n == 1 && match_pattern(T, p->l1.items[0], AS_BOX(v)->v, env);
        if (!strcmp(nm, "Err")) return v.t == T_ERR && p->l1.n == 1 && match_pattern(T, p->l1.items[0], AS_BOX(v)->v, env);
        if (v.t != T_INST) return 0;
        in = AS_INST(v);
        if (in->cls->name != p->name) {
            /* class pattern Circle(r) on a plain class: match fields positionally */
            return 0;
        }
        val = inst_field(in, S_value);
        if (!val) return p->l1.n == 0;
        if (p->l1.n == 1 && in->cls->nvariant_fields <= 1) return match_pattern(T, p->l1.items[0], val->v, env);
        if (val->v.t == T_LIST) {
            int64_t i;
            if (AS_LIST(val->v)->len != p->l1.n) return 0;
            for (i = 0; i < p->l1.n; i++) if (!match_pattern(T, p->l1.items[i], AS_LIST(val->v)->items[i], env)) return 0;
            return 1;
        }
        return p->l1.n == 1 && match_pattern(T, p->l1.items[0], val->v, env);
    }
    case P_OR: {
        int saved = env->n;
        if (match_pattern(T, p->a, v, env)) return 1;
        if (T->sig) return 0;
        env->n = saved;
        if (env->idx) { env->idx = NULL; env->icap = 0; if (env->n > 12) env_reindex(env); }
        return match_pattern(T, p->b, v, env);
    }
    default:
        rt_error(T, "unsupported pattern");
        return 0;
    }
}

/* evaluate arm list; *matched set to 1 if an arm ran */
static Value run_arms(Ctx *T, NodeList *arms, Value v, Env *env, int *matched) {
    int i;
    *matched = 0;
    for (i = 0; i < arms->n; i++) {
        Node *arm = arms->items[i];
        Env *me = env_new(env);
        if (!match_pattern(T, arm->a, v, me)) { CHECK(T); continue; }
        CHECK(T);
        if (arm->b) {
            Value g = eval(T, arm->b, me);
            CHECK(T);
            if (!truthy(g)) continue;
        }
        *matched = 1;
        if (arm->c->kind == N_BLOCK) return exec_body(T, arm->c, me);
        if (arm->c->kind >= N_BLOCK && arm->c->kind <= N_RECEIVE && arm->c->kind != N_MATCH && arm->c->kind != N_IF) {
            exec_stmt(T, arm->c, me);
            return NONEV;
        }
        return eval(T, arm->c, me);
    }
    return NONEV;
}

/* ═══════════════════════════ shell & sql ══════════════════════════════ */
static void shell_quote(SB *sb, const char *s, size_t n) {
#ifdef _WIN32
    size_t i;
    sb_putc(sb, '"');
    for (i = 0; i < n; i++) {
        if (s[i] == '"') sb_puts(sb, "\\\"");
        else if (s[i] == '%') sb_puts(sb, "%%");
        else sb_putc(sb, s[i]);
    }
    sb_putc(sb, '"');
#else
    size_t i;
    int safe = n > 0;
    for (i = 0; i < n; i++) {
        char c = s[i];
        if (!(isalnum((unsigned char)c) || strchr("@%+=:,./-_", c))) { safe = 0; break; }
    }
    if (safe) { sb_put(sb, s, n); return; }
    sb_putc(sb, '\'');
    for (i = 0; i < n; i++) {
        if (s[i] == '\'') sb_puts(sb, "'\\''");
        else sb_putc(sb, s[i]);
    }
    sb_putc(sb, '\'');
#endif
}

static Value eval_shell(Ctx *T, Node *n, Env *env) {
    SB cmd;
    int i;
    plat_proc_result res;
    Value out;
    double timeout = 0;
    sb_init(&cmd);
    for (i = 0; i < n->l1.n; i++) {
        Node *p = n->l1.items[i];
        if (p->kind == N_STR) sb_put(&cmd, AS_STR(p->lit)->data, (size_t)AS_STR(p->lit)->len);
        else {
            Value v = eval(T, p->a, env);
            if (T->sig) { sb_free(&cmd); return NONEV; }
            if (v.t == T_LIST) {
                int64_t k;
                for (k = 0; k < AS_LIST(v)->len; k++) {
                    Value s = to_str(T, AS_LIST(v)->items[k]);
                    if (k) sb_putc(&cmd, ' ');
                    shell_quote(&cmd, AS_STR(s)->data, (size_t)AS_STR(s)->len);
                }
            } else {
                Value s = to_str(T, v);
                shell_quote(&cmd, AS_STR(s)->data, (size_t)AS_STR(s)->len);
            }
        }
    }
    if (policy_check(T, "shell", cmd.buf ? cmd.buf : "") < 0) { sb_free(&cmd); return NONEV; }
    if (T->I->policy && T->I->policy->timeout > 0) timeout = T->I->policy->timeout;
    fflush(stdout);
    BLOCKING_BEGIN(T);
    plat_run(NULL, cmd.buf ? cmd.buf : "", NULL, 0, timeout, 0, 0, &res);
    BLOCKING_END(T);
    sb_free(&cmd);
    out = str_new(res.out, res.outlen);
    {
        extern void shell_set_last(Interp *I, int status, const char *err, size_t errlen);
        shell_set_last(T->I, res.status, res.err, res.errlen);
    }
    plat_proc_result_free(&res);
    return out;
}

static Value eval_sql(Ctx *T, Node *n, Env *env) {
    SB q;
    int i;
    Value params = list_new(4);
    sb_init(&q);
    for (i = 0; i < n->l1.n; i++) {
        Node *p = n->l1.items[i];
        if (p->kind == N_STR) sb_put(&q, AS_STR(p->lit)->data, (size_t)AS_STR(p->lit)->len);
        else {
            Value v = eval(T, p->a, env);
            if (T->sig) { sb_free(&q); return NONEV; }
            if (v.t == T_SOME) v = AS_BOX(v)->v;
            sb_putc(&q, '?');
            list_push(params, v);
        }
    }
    {
        /* trim */
        size_t s = 0, e = q.len;
        Value text;
        while (s < e && isspace((unsigned char)q.buf[s])) s++;
        while (e > s && isspace((unsigned char)q.buf[e - 1])) e--;
        text = str_new(q.buf ? q.buf + s : "", e - s);
        sb_free(&q);
        return sql_query_value(T, text, params);
    }
}

/* ═══════════════════════════ imports ══════════════════════════════════ */
static char *dir_of(const char *path) {
    const char *b = path_basename(path);
    if (b == path) return wk_strdup(".");
    return wk_strndup(path, (size_t)(b - path - 1 > 0 ? b - path - 1 : 1));
}

static char *join_path(const char *dir, const char *rel) {
    size_t a = strlen(dir), b = strlen(rel);
    char *r = (char *)malloc(a + b + 2);
    memcpy(r, dir, a);
    r[a] = PLAT_SEP;
    memcpy(r + a + 1, rel, b + 1);
    return r;
}

const char *(*wk_vfs_read)(const char *path, size_t *len);

static char *norm_vpath(const char *p) {
    /* collapse ./ and ../ in a '/'-separated virtual path */
    char *out = (char *)malloc(strlen(p) + 1), *o = out;
    const char *s = p;
    while (*s) {
        const char *e = s;
        size_t n;
        while (*e && *e != '/' && *e != '\\') e++;
        n = (size_t)(e - s);
        if (n == 1 && s[0] == '.') { /* skip */ }
        else if (n == 2 && s[0] == '.' && s[1] == '.') { if (o > out) { o--; while (o > out && o[-1] != '/') o--; } }
        else if (n) { memcpy(o, s, n); o += n; *o++ = '/'; }
        s = *e ? e + 1 : e;
    }
    if (o > out) o--;
    *o = 0;
    return out;
}

static char *resolve_module(Ctx *T, const char *path, const char *from_file) {
    char *cand, *dir, *withext;
    size_t n = strlen(path);
    const char *wp;
    if (n > 3 && !strcmp(path + n - 3, ".wk")) withext = wk_strdup(path);
    else { withext = (char *)malloc(n + 4); memcpy(withext, path, n); memcpy(withext + n, ".wk", 4); }
    if (wk_vfs_read && from_file && !strncmp(from_file, "<embedded>/", 11)) {
        size_t l;
        char *d = dir_of(from_file), *j, *nv;
        j = (char *)malloc(strlen(d) + strlen(withext) + 2);
        sprintf(j, "%s/%s", d, withext);
        nv = norm_vpath(j + (strncmp(j, "<embedded>/", 11) == 0 ? 11 : 0));
        free(j); free(d);
        j = (char *)malloc(strlen(nv) + 12);
        sprintf(j, "<embedded>/%s", nv);
        free(nv);
        if (wk_vfs_read(j, &l)) { free(withext); return j; }
        free(j);
    }
    if (plat_is_abs(withext)) { if (plat_isfile(withext)) return withext; free(withext); return NULL; }
    dir = dir_of(from_file && *from_file != '<' ? from_file : ".");
    cand = join_path(dir, withext);
    free(dir);
    if (plat_isfile(cand)) { free(withext); return cand; }
    free(cand);
    if (plat_isfile(withext)) return withext;
    wp = plat_getenv("WAKA_PATH");
    if (wp) {
        char *paths = wk_strdup(wp), *tok, *save = paths;
#ifdef _WIN32
        const char *sep = ";";
#else
        const char *sep = ":";
#endif
        for (tok = strtok(paths, sep); tok; tok = strtok(NULL, sep)) {
            cand = join_path(tok, withext);
            if (plat_isfile(cand)) { free(save); free(withext); return cand; }
            free(cand);
        }
        free(save);
    }
    (void)T;
    free(withext);
    return NULL;
}

Value import_wk_module(Ctx *T, const char *path, const char *from_file) {
    char *file = resolve_module(T, path, from_file), *real;
    Value cached, src_v;
    Module *m;
    Program *p;
    Diag d;
    size_t len;
    char *src;
    Env *saved_env;
    if (!file) return rt_error_kind(T, "io", "cannot find module '%s' (looked next to %s, in the current directory and WAKA_PATH)", path, from_file ? from_file : "the script");
    if (!strncmp(file, "<embedded>/", 11)) real = file;
    else { real = plat_realpath(file); free(file); }
    if (map_get(NULL, T->I->modules, str_c(real), &cached)) { free(real); return cached; }
    if (!strncmp(real, "<embedded>/", 11)) {
        const char *vs = wk_vfs_read(real, &len);
        src = wk_strndup(vs, len);
    } else {
        if (policy_path(T, real, 0) < 0) { free(real); return NONEV; }
        src = plat_read_file(real, &len);
    }
    if (!src) { Value e = rt_error_kind(T, "io", "cannot read module '%s'", real); free(real); return e; }
    p = parse_program(src, len, wk_strdup(real), 0, &d);
    free(src);
    if (!p) {
        rt_error_kind(T, "syntax", "%s:%d:%d: %s", d.file, d.line, d.col, d.message ? d.message : "syntax error");
        free(real);
        return NONEV;
    }
    interp_expand_macros(T->I, p);
    T->I->programs = (Program **)realloc(T->I->programs, sizeof(Program *) * (size_t)(T->I->nprograms + 1));
    T->I->programs[T->I->nprograms++] = p;
    m = (Module *)gc_alloc(sizeof(Module), GC_SCAN);
    {
        const char *b = path_basename(real);
        size_t bl = strlen(b);
        if (bl > 3 && !strcmp(b + bl - 3, ".wk")) bl -= 3;
        m->name = sym_intern(b, bl);
    }
    m->env = env_new(T->I->builtins);
    src_v = v_obj(T_MODULE, m);
    map_set(T, T->I->modules, str_c(real), src_v);
    saved_env = NULL;
    (void)saved_env;
    {
        const char *sf = T->file;
        int sl = T->line;
        interp_run(T, p, m->env);
        T->file = sf;
        T->line = sl;
    }
    free(real);
    if (T->sig) return NONEV;
    return src_v;
}

static void exec_import(Ctx *T, Node *n, Env *env) {
    Value mod;
    Sym *alias = n->name;
    const char *path = n->str;
    if (n->lit.t == T_STR) {
        const char *lang = AS_STR(n->lit)->data;
        if (policy_check(T, "ffi", lang) < 0) return;
        mod = ffi_import(T, lang, path);
        CHECKV(T);
        if (!alias) {
            const char *b = path_basename(path);
            char buf[256];
            size_t bl;
            if (!strcmp(lang, "python") || !strcmp(lang, "java")) {
                const char *dot = strrchr(path, '.');
                b = dot ? dot + 1 : path;
            }
            snprintf(buf, sizeof buf, "%s", b);
            if (!strcmp(lang, "c") || !strcmp(lang, "cpp")) {
                char *dot;
                if (!strncmp(buf, "lib", 3)) memmove(buf, buf + 3, strlen(buf + 3) + 1);
                dot = strchr(buf, '.');
                if (dot) *dot = 0;
            } else if (!strcmp(lang, "js")) {
                char *dot = strrchr(buf, '.');
                if (dot && dot != buf) *dot = 0;
            }
            bl = strlen(buf);
            alias = sym_intern(buf, bl);
        }
        env_define(env, alias, mod, 0);
        return;
    }
    if (n->flags & NF_PAREN) {
        /* bare identifier: builtin module or a .wk file */
        Slot *s = env_find(T->I->builtins, sym_c(path));
        if (s && !strchr(path, '.')) {
            env_define(env, alias ? alias : sym_c(path), s->v, 0);
            return;
        }
        {
            SB p2;
            size_t i;
            sb_init(&p2);
            for (i = 0; path[i]; i++) sb_putc(&p2, path[i] == '.' ? '/' : path[i]);
            mod = import_wk_module(T, p2.buf, n->file ? n->file : T->I->file);
            sb_free(&p2);
        }
    } else mod = import_wk_module(T, path, n->file ? n->file : T->I->file);
    CHECKV(T);
    if (!alias) alias = AS_MODULE(mod)->name;
    env_define(env, alias, mod, 0);
}

/* ═══════════════════════════ goroutines & actors ══════════════════════ */
typedef struct GoStart { Interp *I; Value fn; Value args; Node *block; Env *env; Value self; } GoStart;

static void go_entry2(GoStart *gs, void *base) {
    WThread *th = thread_register(base);
    Ctx *T;
    gil_acquire(th);
    gc_unpin(gs);
    T = ctx_new(gs->I, th);
    T->file = gs->I->file;
    if (gs->block) {
        exec_stmt(T, gs->block, env_new(gs->env));
        if (T->sig == SIG_RETURN) T->sig = SIG_NONE;
    } else {
        Args a;
        memset(&a, 0, sizeof a);
        if (gs->args.t == T_LIST) { a.argc = (int)AS_LIST(gs->args)->len; a.argv = AS_LIST(gs->args)->items; }
        call_value(T, gs->fn, &a);
    }
    if (T->sig == SIG_ERROR || T->sig == SIG_PANIC) {
        SB sb;
        sb_init(&sb);
        sb_puts(&sb, "[goroutine error] ");
        interp_error_text(T, &sb, 0);
        sb_putc(&sb, '\n');
        sink_write(T->I, 1, sb.buf, sb.len);
        sb_free(&sb);
    } else if (T->sig == SIG_EXIT) {
        fflush(stdout);
        fflush(stderr);
        exit((int)T->sigval.u.i);
    }
    gil_release(th);
    thread_unregister(th);
}
static void go_entry(void *arg) {
    volatile char base = 0;
    go_entry2((GoStart *)arg, (void *)&base);
}

int spawn_thread(Ctx *T, Value fn, Value args, Node *block, Env *env) {
    GoStart *gs = (GoStart *)gc_alloc(sizeof(GoStart), GC_SCAN);
    gs->I = T->I;
    gs->fn = fn;
    gs->args = args;
    gs->block = block;
    gs->env = env;
    gc_pin(gs);
    if (plat_thread_start(go_entry, gs, 16u << 20) != 0) {
        gc_unpin(gs);
        rt_error(T, "could not start a goroutine thread");
        return -1;
    }
    return 0;
}

static void exec_go(Ctx *T, Node *n, Env *env) {
    Node *e = n->a;
    if (policy_check(T, "threads", "go") < 0) return;
    if (e->kind == N_CALL) {
        Value fn, args;
        int i;
        if (e->a->kind == N_MEMBER) {
            Value obj = eval(T, e->a->a, env);
            CHECKV(T);
            fn = get_attr(T, obj, e->a->name);
        } else fn = eval(T, e->a, env);
        CHECKV(T);
        args = list_new(e->l1.n);
        for (i = 0; i < e->l1.n; i++) {
            Value v = eval(T, e->l1.items[i], env);
            CHECKV(T);
            list_push(args, v);
        }
        spawn_thread(T, fn, args, NULL, NULL);
        return;
    }
    if (e->kind == N_BLOCK) { spawn_thread(T, v_none(), v_none(), e, env); return; }
    {
        Value fn = eval(T, e, env);
        CHECKV(T);
        if (fn.t == T_FUNC || fn.t == T_BUILTIN || fn.t == T_BOUND) spawn_thread(T, fn, list_new(0), NULL, NULL);
        else rt_error_kind(T, "type", "'go' needs a function call, closure or block");
    }
}

extern Chan *chan_make(int64_t cap);
extern int chan_recv(Ctx *T, Chan *c, double timeout, Value *out);

static Value eval_spawn(Ctx *T, Node *n, Env *env) {
    Node *e = n->a;
    Value cls, inst;
    Args a;
    Value *argv = NULL;
    int i;
    Value *run;
    memset(&a, 0, sizeof a);
    if (e->kind == N_CALL) {
        if (e->a->kind == N_MEMBER && e->a->name == S_new) cls = eval(T, e->a->a, env);
        else cls = eval(T, e->a, env);
        CHECK(T);
        argv = (Value *)gc_alloc(sizeof(Value) * (size_t)(e->l1.n + 1), GC_SCAN);
        for (i = 0; i < e->l1.n; i++) { argv[i] = eval(T, e->l1.items[i], env); CHECK(T); }
        a.argc = e->l1.n;
        a.argv = argv;
        if (e->nsyms) {
            a.nkw = e->nsyms;
            a.kwn = e->syms;
            a.kwv = (Value *)gc_alloc(sizeof(Value) * (size_t)e->nsyms, GC_SCAN);
            for (i = 0; i < e->nsyms; i++) { a.kwv[i] = eval(T, e->l2.items[i], env); CHECK(T); }
        }
    } else {
        cls = eval(T, e, env);
        CHECK(T);
    }
    if (cls.t != T_CLASS) return rt_error_kind(T, "type", "spawn needs an actor or class, got %s", type_name(cls));
    inst = instantiate(T, AS_CLASS(cls), &a);
    CHECK(T);
    AS_INST(inst)->mailbox = chan_make(0);
    run = class_find_method(AS_INST(inst)->cls, S_run);
    if (run) spawn_thread(T, mk_bound(*run, inst), list_new(0), NULL, NULL);
    return inst;
}

static void exec_receive(Ctx *T, Node *n, Env *env) {
    Slot *s = env_find(env, S_self);
    Value msg, timeout;
    double to = 0.1;
    int matched;
    if (!s || s->v.t != T_INST || !AS_INST(s->v)->mailbox) { AT(T, n); rt_error(T, "'receive' can only be used inside an actor method"); return; }
    if (n->a) {
        timeout = eval(T, n->a, env);
        CHECKV(T);
        to = num_f(timeout);
    }
    if (!chan_recv(T, AS_INST(s->v)->mailbox, to <= 0 ? 0.000001 : to, &msg)) return;
    CHECKV(T);
    run_arms(T, &n->l1, msg, env, &matched);
}

/* ═══════════════════════════ statements ═══════════════════════════════ */
static Sym *loop_label(Node *n) { return n->ndecos ? n->decos[n->ndecos - 1] : NULL; }

/* returns 1 if the loop should stop */
static int loop_signal(Ctx *T, Node *loop) {
    if (T->sig == SIG_BREAK) {
        if (!T->label || T->label == loop_label(loop)) { T->sig = SIG_NONE; T->label = NULL; }
        return 1;
    }
    if (T->sig == SIG_CONTINUE) {
        if (!T->label || T->label == loop_label(loop)) { T->sig = SIG_NONE; T->label = NULL; return 0; }
        return 1;
    }
    return T->sig != SIG_NONE;
}

static int block_needs_env(Node *b) {
    int i;
    if (b->flags & NF_STATIC) return (b->flags & NF_PUB) != 0;
    b->flags |= NF_STATIC;
    for (i = 0; i < b->l1.n; i++) {
        int k = b->l1.items[i]->kind;
        if (k == N_LET || k == N_CONST || k == N_FN || k == N_CLASS || k == N_STRUCT || k == N_ENUM || k == N_ACTOR ||
            k == N_INTERFACE || k == N_IMPORT || k == N_MODULE || k == N_ASSIGN || k == N_PYBLOCK) {
            b->flags |= NF_PUB;
            return 1;
        }
    }
    return 0;
}

static void exec_block_in(Ctx *T, Node *b, Env *env) {
    int i;
    for (i = 0; i < b->l1.n; i++) {
        exec_stmt(T, b->l1.items[i], env);
        if (T->sig) return;
    }
}
static void exec_block(Ctx *T, Node *b, Env *env) {
    exec_block_in(T, b, block_needs_env(b) ? env_new(env) : env);
}

static void destructure(Ctx *T, Node *n, Value v, Env *env, int flags) {
    Value *items;
    int64_t len, i;
    if (v.t == T_LIST) { items = AS_LIST(v)->items; len = AS_LIST(v)->len; }
    else if (v.t == T_TUPLE) { items = AS_TUPLE(v)->items; len = AS_TUPLE(v)->len; }
    else if (v.t == T_MAP && n->nsyms) {
        for (i = 0; i < n->nsyms; i++) {
            Value fv = v_none();
            map_get(NULL, v, n->syms[i]->str, &fv);
            env_define(env, n->syms[i], fv, flags);
        }
        return;
    } else if (v.t == T_INST) {
        for (i = 0; i < n->nsyms; i++) {
            Slot *f = inst_field(AS_INST(v), n->syms[i]);
            env_define(env, n->syms[i], f ? f->v : v_none(), flags);
        }
        return;
    } else { AT(T, n); rt_error_kind(T, "type", "cannot destructure %s into %d names", type_name(v), n->nsyms); return; }
    if (len != n->nsyms) { AT(T, n); rt_error_kind(T, "value", "cannot unpack %lld values into %d names", (long long)len, n->nsyms); return; }
    for (i = 0; i < len; i++) env_define(env, n->syms[i], items[i], flags);
}

static void assign_to(Ctx *T, Node *tgt, Value v, Env *env) {
    switch (tgt->kind) {
    case N_IDENT: AT(T, tgt); env_assign(T, env, tgt->name, v); return;
    case N_MEMBER: {
        Value obj = eval(T, tgt->a, env);
        CHECKV(T);
        AT(T, tgt);
        set_attr(T, obj, tgt->name, v);
        return;
    }
    case N_INDEX: {
        Value obj = eval(T, tgt->a, env), idx;
        CHECKV(T);
        idx = eval(T, tgt->b, env);
        CHECKV(T);
        AT(T, tgt);
        index_set(T, obj, idx, v);
        return;
    }
    case N_DEREF: assign_to(T, tgt->a, v, env); return;
    case N_TUPLE: {
        Value *items;
        int64_t len, i;
        if (v.t == T_LIST) { items = AS_LIST(v)->items; len = AS_LIST(v)->len; }
        else if (v.t == T_TUPLE) { items = AS_TUPLE(v)->items; len = AS_TUPLE(v)->len; }
        else { AT(T, tgt); rt_error_kind(T, "type", "cannot unpack %s", type_name(v)); return; }
        if (len != tgt->l1.n) { AT(T, tgt); rt_error_kind(T, "value", "cannot unpack %lld values into %d targets", (long long)len, tgt->l1.n); return; }
        {
            Value *copy = (Value *)gc_alloc(sizeof(Value) * (size_t)(len ? len : 1), GC_SCAN);
            memcpy(copy, items, sizeof(Value) * (size_t)len);
            for (i = 0; i < len; i++) { assign_to(T, tgt->l1.items[i], copy[i], env); CHECKV(T); }
        }
        return;
    }
    default: AT(T, tgt); rt_error(T, "invalid assignment target"); return;
    }
}

static int compound_op(int op) {
    switch (op) {
    case TK_PLUSEQ: return TK_PLUS; case TK_MINUSEQ: return TK_MINUS; case TK_STAREQ: return TK_STAR;
    case TK_SLASHEQ: return TK_SLASH; case TK_PERCENTEQ: return TK_PERCENT; case TK_STARSTAREQ: return TK_STARSTAR;
    case TK_AMPEQ: return TK_AMP; case TK_PIPEEQ: return TK_PIPE; case TK_CARETEQ: return TK_CARET;
    case TK_LSHIFTEQ: return TK_LSHIFT; case TK_RSHIFTEQ: return TK_RSHIFT;
    default: return 0;
    }
}

static void exec_for_in(Ctx *T, Node *n, Env *env) {
    Value it = eval(T, n->a, env);
    int64_t i, len;
    CHECKV(T);
    if (it.t == T_RANGE) {
        Range *r = AS_RANGE(it);
        len = range_len(r);
        for (i = 0; i < len; i++) {
            Env *le = env_new(env);
            Value x = v_int(range_at(r, i));
            if (n->nsyms > 1) destructure(T, n, x, le, 0); else env_define(le, n->name, x, 0);
            exec_block_in(T, n->b, le);
            if (loop_signal(T, n)) return;
            interp_tick(T);
            if (T->sig) return;
        }
        return;
    }
    if (it.t == T_CHAN) {
        for (;;) {
            Value x;
            Env *le;
            if (!chan_recv(T, AS_CHAN(it), -1, &x)) return;
            CHECKV(T);
            le = env_new(env);
            if (n->nsyms > 1) destructure(T, n, x, le, 0); else env_define(le, n->name, x, 0);
            exec_block_in(T, n->b, le);
            if (loop_signal(T, n)) return;
        }
    }
    if (it.t == T_MAP && n->nsyms == 2) {
        Value k, v;
        int64_t pos = 0;
        Value snap = list_new(AS_MAP(it)->len);
        while (map_iter(it, &pos, &k, &v)) { Value pair[2]; pair[0] = k; pair[1] = v; list_push(snap, tuple_from(pair, 2)); }
        it = snap;
    } else it = iter_to_list(T, it);
    CHECKV(T);
    len = AS_LIST(it)->len;
    for (i = 0; i < AS_LIST(it)->len; i++) {
        Env *le = env_new(env);
        Value x = AS_LIST(it)->items[i];
        if (n->nsyms > 1) { destructure(T, n, x, le, 0); CHECKV(T); }
        else env_define(le, n->name, x, 0);
        exec_block_in(T, n->b, le);
        if (loop_signal(T, n)) return;
        interp_tick(T);
        if (T->sig) return;
    }
    (void)len;
}

void exec_stmt(Ctx *T, Node *n, Env *env) {
    T->line = n->line;
    T->col = n->col;
    if (n->file) T->file = n->file;
    switch (n->kind) {
    case N_EXPR: eval(T, n->a, env); return;
    case N_LET: case N_CONST: {
        Value v = n->a ? eval(T, n->a, env) : v_none();
        int flags = (n->kind == N_CONST || !(n->flags & NF_MUTABLE)) ? SLOT_CONST : 0;
        CHECKV(T);
        if (n->nsyms > 1) { destructure(T, n, v, env, flags); return; }
        env_define(env, n->name, v, flags);
        return;
    }
    case N_ASSIGN: {
        Value v;
        if (n->op == TK_EQ) {
            v = eval(T, n->b, env);
            CHECKV(T);
            assign_to(T, n->a, v, env);
            return;
        }
        {
            Value cur = eval(T, n->a, env), rhs;
            int bop = compound_op(n->op);
            CHECKV(T);
            rhs = eval(T, n->b, env);
            CHECKV(T);
            T->line = n->line;
            if (bop == TK_PLUS && cur.t == T_LIST && n->a->kind != N_INDEX) {
                /* in-place extend for lists (a += [x]) */
                Value it = iter_to_list(T, rhs);
                int64_t i;
                CHECKV(T);
                for (i = 0; i < AS_LIST(it)->len; i++) list_push(cur, AS_LIST(it)->items[i]);
                v = cur;
                if (n->a->kind == N_IDENT) {
                    Slot *s = env_find(env, n->a->name);
                    if (s && (s->flags & SLOT_CONST)) {
                        rt_error_kind(T, "type", "cannot reassign immutable variable '%s' (declare it with 'var' instead of 'let')", n->a->name->name);
                        return;
                    }
                }
                return;
            }
            v = binop(T, bop, cur, rhs);
            CHECKV(T);
            assign_to(T, n->a, v, env);
        }
        return;
    }
    case N_RETURN: {
        Value v = n->a ? eval(T, n->a, env) : v_none();
        CHECKV(T);
        T->sig = SIG_RETURN;
        T->sigval = v;
        return;
    }
    case N_BREAK: T->sig = SIG_BREAK; T->label = n->name; return;
    case N_CONTINUE: T->sig = SIG_CONTINUE; T->label = n->name; return;
    case N_BLOCK: exec_block(T, n, env); return;
    case N_UNSAFE: exec_block(T, n->a, env); return;
    case N_IF: {
        Value c = eval(T, n->a, env);
        int i;
        CHECKV(T);
        if (truthy(c)) { exec_block(T, n->b, env); return; }
        for (i = 0; i < n->l1.n; i++) {
            Node *ei = n->l1.items[i];
            c = eval(T, ei->a, env);
            CHECKV(T);
            if (truthy(c)) { exec_block(T, ei->b, env); return; }
        }
        if (n->c) exec_block(T, n->c, env);
        return;
    }
    case N_WHILE:
        for (;;) {
            Value c = eval(T, n->a, env);
            CHECKV(T);
            if (!truthy(c)) return;
            exec_block(T, n->b, env);
            if (loop_signal(T, n)) return;
            interp_tick(T);
            if (T->sig) return;
        }
    case N_DOWHILE:
        for (;;) {
            Value c;
            exec_block(T, n->b, env);
            if (loop_signal(T, n)) return;
            c = eval(T, n->a, env);
            CHECKV(T);
            if (!truthy(c)) return;
            interp_tick(T);
            if (T->sig) return;
        }
    case N_FORIN: exec_for_in(T, n, env); return;
    case N_FORC: {
        Env *le = env_new(env);
        if (n->a) {
            if (n->a->kind == N_LET) {
                Value v = n->a->a ? eval(T, n->a->a, le) : v_none();
                CHECKV(T);
                env_define(le, n->a->name, v, 0);
            } else exec_stmt(T, n->a, le);
            CHECKV(T);
        }
        for (;;) {
            if (n->b) {
                Value c = eval(T, n->b, le);
                CHECKV(T);
                if (!truthy(c)) return;
            }
            exec_block(T, n->d, le);
            if (loop_signal(T, n)) return;
            if (n->c) {
                if (n->c->kind == N_ASSIGN) exec_stmt(T, n->c, le);
                else eval(T, n->c, le);
                CHECKV(T);
            }
            interp_tick(T);
            if (T->sig) return;
        }
    }
    case N_FN: {
        Value fv = mk_func(n, env, n->name, NULL);
        env_define(env, n->name, fv, 0);
        return;
    }
    case N_CLASS: exec_classlike(T, n, env, 0); return;
    case N_STRUCT: exec_classlike(T, n, env, CLS_STRUCT); return;
    case N_ACTOR: exec_classlike(T, n, env, CLS_ACTOR); return;
    case N_INTERFACE: {
        Class *c = class_new(n->name);
        int i;
        c->decl = n;
        c->env = env;
        c->flags = CLS_INTERFACE;
        for (i = 0; i < n->l2.n; i++) class_add_method(c, n->l2.items[i]->name, mk_func(n->l2.items[i], env, n->l2.items[i]->name, c));
        env_define(env, n->name, v_obj(T_CLASS, c), 0);
        return;
    }
    case N_IMPL: exec_impl(T, n, env); return;
    case N_ENUM: exec_enum(T, n, env); return;
    case N_IMPORT: exec_import(T, n, env); return;
    case N_MODULE: {
        Module *m = (Module *)gc_alloc(sizeof(Module), GC_SCAN);
        m->name = n->name;
        m->env = env_new(env);
        exec_block_in(T, n->a, m->env);
        CHECKV(T);
        env_define(env, n->name, v_obj(T_MODULE, m), 0);
        return;
    }
    case N_MACRO: return;   /* expanded before execution */
    case N_DEFER: {
        Defer *d = (Defer *)gc_alloc(sizeof(Defer), GC_SCAN);
        d->expr = n->a;
        d->env = env;
        d->next = T->defers;
        T->defers = d;
        return;
    }
    case N_GO: exec_go(T, n, env); return;
    case N_PYBLOCK:
        if (T->I->web_mode) { rt_error_kind(T, "permission", "pyblock is disabled in web pages; use 'import python' instead"); return; }
        if (policy_check(T, "ffi", "pyblock") < 0) return;
        ffi_pyblock(T, n->str, env);
        return;
    case N_RECEIVE: exec_receive(T, n, env); return;
    default:
        eval(T, n, env);
        return;
    }
}

/* ═══════════════════════════ expressions ══════════════════════════════ */
static Value eval_fstr(Ctx *T, Node *n, Env *env) {
    SB sb;
    int i;
    sb_init(&sb);
    for (i = 0; i < n->l1.n; i++) {
        Node *p = n->l1.items[i];
        if (p->kind == N_STR) { sb_put(&sb, AS_STR(p->lit)->data, (size_t)AS_STR(p->lit)->len); continue; }
        {
            Value v = eval(T, p->a, env);
            if (T->sig) { sb_free(&sb); return NONEV; }
            if (p->flags & NF_PUB) sb_put(&sb, AS_STR(p->lit)->data, (size_t)AS_STR(p->lit)->len);
            if (p->op == 'r') {
                if (p->str) { SB r; sb_init(&r); value_repr(T, v, &r); v = str_from_sb(&r); }
                else { value_repr(T, v, &sb); continue; }
            }
            if (p->str) {
                AT(T, p);
                if (format_spec(T, v, p->str, p->slen, &sb) < 0) { sb_free(&sb); return NONEV; }
            } else {
                value_str(T, v, &sb);
                if (T->sig) { sb_free(&sb); return NONEV; }
            }
        }
    }
    return str_from_sb(&sb);
}

static Value eval_args(Ctx *T, Node *call, Env *env, Args *a, Value first, int has_first) {
    int i, n = call->l1.n + (has_first ? 1 : 0), k = 0;
    Value *argv;
    int spread = 0;
    for (i = 0; i < call->l1.n; i++) if (call->l1.items[i]->kind == N_UNARY && call->l1.items[i]->op == TK_DOTDOT) spread = 1;
    memset(a, 0, sizeof *a);
    if (spread) {
        Value lst = list_new(n);
        if (has_first) list_push(lst, first);
        for (i = 0; i < call->l1.n; i++) {
            Node *an = call->l1.items[i];
            if (an->kind == N_UNARY && an->op == TK_DOTDOT) {
                Value sv = eval(T, an->a, env), sl;
                int64_t j;
                CHECK(T);
                sl = iter_to_list(T, sv);
                CHECK(T);
                for (j = 0; j < AS_LIST(sl)->len; j++) list_push(lst, AS_LIST(sl)->items[j]);
            } else {
                Value v = eval(T, an, env);
                CHECK(T);
                list_push(lst, v);
            }
        }
        a->argc = (int)AS_LIST(lst)->len;
        a->argv = AS_LIST(lst)->items;
    } else {
        argv = (Value *)gc_alloc(sizeof(Value) * (size_t)(n ? n : 1), GC_SCAN);
        if (has_first) argv[k++] = first;
        for (i = 0; i < call->l1.n; i++) {
            argv[k++] = eval(T, call->l1.items[i], env);
            CHECK(T);
        }
        a->argc = n;
        a->argv = argv;
    }
    if (call->nsyms) {
        a->nkw = call->nsyms;
        a->kwn = call->syms;
        a->kwv = (Value *)gc_alloc(sizeof(Value) * (size_t)call->nsyms, GC_SCAN);
        for (i = 0; i < call->nsyms; i++) {
            a->kwv[i] = eval(T, call->l2.items[i], env);
            CHECK(T);
        }
    }
    return NONEV;
}

static Value eval_call(Ctx *T, Node *n, Env *env, Value pipe_first, int has_pipe) {
    Args a;
    Node *callee = n->a;
    if (callee->kind == N_MEMBER || callee->kind == N_OPTMEMBER) {
        Value obj = eval(T, callee->a, env);
        CHECK(T);
        if (callee->kind == N_OPTMEMBER && obj.t == T_NONE) return NONEV;
        eval_args(T, n, env, &a, pipe_first, has_pipe);
        CHECK(T);
        AT(T, n);
        switch (obj.t) {
        case T_INST: {
            Inst *in = AS_INST(obj);
            Value *m = class_find_method(in->cls, callee->name);
            Slot *f;
            if (m) {
                if (m->t == T_FUNC) return call_func(T, AS_FUNC(*m), &a, obj);
                return call_value(T, *m, &a);
            }
            f = inst_field(in, callee->name);
            if (f) return call_value(T, f->v, &a);
            if (in->mailbox && callee->name == S_send) {
                extern int chan_send(Ctx *T, Chan *c, Value v);
                if (a.argc != 1) return rt_error_kind(T, "type", "send() takes one message");
                chan_send(T, in->mailbox, a.argv[0]);
                return NONEV;
            }
            break;
        }
        case T_CLASS: {
            Class *c = AS_CLASS(obj);
            Value *m;
            if (callee->name == S_new && !(c->flags & CLS_VARIANT)) return instantiate(T, c, &a);
            m = class_find_static(c, callee->name);
            if (m) return call_value(T, *m, &a);
            m = class_find_method(c, callee->name);
            if (m) {
                if (m->t == T_FUNC) {
                    /* static call; a method with a self param called on the class binds the first arg as self */
                    Func *f = AS_FUNC(*m);
                    if (f->decl->l1.n && f->decl->l1.items[0]->name == S_self && a.argc > 0) {
                        Args b = a;
                        b.argv = a.argv + 1;
                        b.argc = a.argc - 1;
                        return call_func(T, f, &b, a.argv[0]);
                    }
                    return call_func(T, f, &a, v_none());
                }
                return call_value(T, *m, &a);
            }
            return rt_error_kind(T, "name", "%s '%s' has no method '%s'", (c->flags & CLS_ENUM) ? "enum" : "class", c->name->name, callee->name->name);
        }
        case T_MODULE: {
            Slot *s = env_find_local(AS_MODULE(obj)->env, callee->name);
            if (!s) return rt_error_kind(T, "name", "module '%s' has no function '%s'", AS_MODULE(obj)->name->name, callee->name->name);
            return call_value(T, s->v, &a);
        }
        case T_NATIVE: {
            Value fn = get_attr(T, obj, callee->name);
            CHECK(T);
            return call_value(T, fn, &a);
        }
        case T_MAP: {
            /* a function stored under a key wins over map methods only if the key exists */
            Value fv;
            if (map_get(NULL, obj, callee->name->str, &fv) && (fv.t == T_FUNC || fv.t == T_BUILTIN || fv.t == T_BOUND))
                return call_value(T, fv, &a);
            break;
        }
        default: break;
        }
        {
            int found = 0;
            Value r = builtin_method(T, obj, callee->name, &a, &found);
            if (found || T->sig) return r;
        }
        if (obj.t == T_INST)
            return rt_error_kind(T, "name", "'%s' has no method '%s'", AS_INST(obj)->cls->name->name, callee->name->name);
        if (obj.t == T_NONE)
            return rt_error_kind(T, "type", "cannot call method '%s' on none (use ?. for optional calls)", callee->name->name);
        return rt_error_kind(T, "name", "%s has no method '%s'", type_name(obj), callee->name->name);
    }
    {
        Value fn = eval(T, callee, env);
        CHECK(T);
        eval_args(T, n, env, &a, pipe_first, has_pipe);
        CHECK(T);
        AT(T, n);
        return call_value(T, fn, &a);
    }
}

static Value eval_ident(Ctx *T, Node *n, Env *env) {
    Slot *s = env_find(env, n->name);
    if (s) return s->v;
    if (n->name == S_super) {
        Slot *self = env_find(env, S_self);
        Class *owner = cur_owner_tls(T);
        if (self && owner) {
            Value sv = native_new(&SUPER_T, owner->parent);
            AS_NATIVE(sv)->data = self->v;
            return sv;
        }
    }
    AT(T, n);
    {
        /* suggestion: closest name */
        const char *best = NULL;
        size_t bestd = 3, nl = strlen(n->name->name);
        Env *e;
        for (e = env; e; e = e->parent) {
            int i;
            for (i = 0; i < e->n; i++) {
                const char *cand = e->slots[i].name->name;
                size_t cl = strlen(cand), d = 0, k;
                if (cl + 2 < nl || nl + 2 < cl) continue;
                for (k = 0; k < cl && k < nl; k++) if (tolower((unsigned char)cand[k]) != tolower((unsigned char)n->name->name[k])) d++;
                d += cl > nl ? cl - nl : nl - cl;
                if (d < bestd) { bestd = d; best = cand; }
            }
        }
        if (best) return rt_error_kind(T, "name", "undefined name '%s' (did you mean '%s'?)", n->name->name, best);
    }
    return rt_error_kind(T, "name", "undefined name '%s'", n->name->name);
}

Value eval(Ctx *T, Node *n, Env *env) {
    switch (n->kind) {
    case N_INT: case N_FLOAT: case N_BOOL: case N_STR: return n->lit;
    case N_NONE: return NONEV;
    case N_FSTR: return eval_fstr(T, n, env);
    case N_IDENT: return eval_ident(T, n, env);
    case N_ARRAY: {
        Value l = list_new(n->l1.n);
        int i;
        for (i = 0; i < n->l1.n; i++) {
            Node *e = n->l1.items[i];
            if (e->kind == N_UNARY && e->op == TK_DOTDOT) {
                Value sv = eval(T, e->a, env), sl;
                int64_t j;
                CHECK(T);
                sl = iter_to_list(T, sv);
                CHECK(T);
                for (j = 0; j < AS_LIST(sl)->len; j++) list_push(l, AS_LIST(sl)->items[j]);
                continue;
            }
            {
                Value v = eval(T, e, env);
                CHECK(T);
                list_push(l, v);
            }
        }
        return l;
    }
    case N_TUPLE: {
        Value t = tuple_new(n->l1.n);
        int i;
        for (i = 0; i < n->l1.n; i++) { AS_TUPLE(t)->items[i] = eval(T, n->l1.items[i], env); CHECK(T); }
        return t;
    }
    case N_MAP: {
        Value m = map_new();
        int i;
        for (i = 0; i < n->l1.n; i++) {
            Value k, v;
            Node *kn = n->l1.items[i];
            k = eval(T, kn, env);
            CHECK(T);
            v = eval(T, n->l2.items[i], env);
            CHECK(T);
            AT(T, kn);
            if (map_set(T, m, k, v) < 0) return NONEV;
        }
        return m;
    }
    case N_STRUCTLIT: {
        Slot *s = env_find(env, n->name);
        Class *c;
        Inst *in;
        int i;
        AT(T, n);
        if (!s) return rt_error_kind(T, "name", "undefined struct or class '%s'", n->name->name);
        if (s->v.t == T_MAP && n->nsyms == 0) return s->v;
        if (s->v.t != T_CLASS) return rt_error_kind(T, "type", "'%s' is not a struct or class", n->name->name);
        c = AS_CLASS(s->v);
        if (c->flags & (CLS_ENUM | CLS_INTERFACE)) return rt_error_kind(T, "type", "cannot build '%s' with a struct literal", n->name->name);
        in = (Inst *)gc_alloc(sizeof(Inst), GC_SCAN);
        in->cls = c;
        if (n->a) {
            Value base = eval(T, n->a, env);
            CHECK(T);
            if (base.t == T_INST) for (i = 0; i < AS_INST(base)->n; i++) inst_set(in, AS_INST(base)->fields[i].name, AS_INST(base)->fields[i].v);
        } else {
            init_fields(T, c, in);
            CHECK(T);
        }
        for (i = 0; i < n->nsyms; i++) {
            Value v = eval(T, n->l1.items[i], env);
            CHECK(T);
            inst_set(in, n->syms[i], v);
        }
        return v_obj(T_INST, in);
    }
    case N_MEMBER: {
        Value obj = eval(T, n->a, env);
        CHECK(T);
        AT(T, n);
        return get_attr(T, obj, n->name);
    }
    case N_OPTMEMBER: {
        Value obj = eval(T, n->a, env);
        CHECK(T);
        if (obj.t == T_NONE) return NONEV;
        if (obj.t == T_SOME) obj = AS_BOX(obj)->v;
        AT(T, n);
        if (obj.t == T_MAP) { Value out; if (map_get(NULL, obj, n->name->str, &out)) return out; }
        return get_attr(T, obj, n->name);
    }
    case N_INDEX: {
        Value obj = eval(T, n->a, env), idx;
        CHECK(T);
        idx = eval(T, n->b, env);
        CHECK(T);
        AT(T, n);
        return index_get(T, obj, idx);
    }
    case N_OPTINDEX: {
        Value obj = eval(T, n->a, env), idx;
        CHECK(T);
        if (obj.t == T_NONE) return NONEV;
        idx = eval(T, n->b, env);
        CHECK(T);
        AT(T, n);
        if ((obj.t == T_LIST || obj.t == T_TUPLE) && idx.t == T_INT) {
            int64_t len = obj.t == T_LIST ? AS_LIST(obj)->len : AS_TUPLE(obj)->len, i = idx.u.i < 0 ? idx.u.i + len : idx.u.i;
            if (i < 0 || i >= len) return NONEV;
        }
        return index_get(T, obj, idx);
    }
    case N_SLICE: {
        Value obj = eval(T, n->a, env), s = v_none(), e = v_none(), st = v_none();
        CHECK(T);
        if (n->b) { s = eval(T, n->b, env); CHECK(T); }
        if (n->c) { e = eval(T, n->c, env); CHECK(T); }
        if (n->d) { st = eval(T, n->d, env); CHECK(T); }
        AT(T, n);
        return do_slice(T, obj, s, e, st);
    }
    case N_BINOP: {
        Value l, r;
        if (n->op == TK_AMPAMP) {
            l = eval(T, n->a, env);
            CHECK(T);
            if (!truthy(l)) return l;
            return eval(T, n->b, env);
        }
        if (n->op == TK_PIPEPIPE) {
            l = eval(T, n->a, env);
            CHECK(T);
            if (truthy(l)) return l;
            return eval(T, n->b, env);
        }
        l = eval(T, n->a, env);
        CHECK(T);
        r = eval(T, n->b, env);
        CHECK(T);
        AT(T, n);
        return binop(T, n->op, l, r);
    }
    case N_IN: {
        Value l = eval(T, n->a, env), r;
        int c;
        CHECK(T);
        r = eval(T, n->b, env);
        CHECK(T);
        AT(T, n);
        c = contains(T, r, l);
        CHECK(T);
        return v_bool((n->flags & NF_NOT) ? !c : c);
    }
    case N_UNARY: {
        Value v;
        if (n->op == TK_DOTDOT) return rt_error(T, "spread '..' is only allowed in calls and list literals");
        v = eval(T, n->a, env);
        CHECK(T);
        AT(T, n);
        return unary(T, n->op, v);
    }
    case N_CALL: return eval_call(T, n, env, v_none(), 0);
    case N_CLOSURE: return mk_func(n, env, NULL, NULL);
    case N_TERNARY: {
        Value c = eval(T, n->a, env);
        CHECK(T);
        return eval(T, truthy(c) ? n->b : n->c, env);
    }
    case N_CAST: {
        Value v = eval(T, n->a, env);
        CHECK(T);
        AT(T, n);
        if (n->flags & NF_NOT) {   /* `is` type test */
            int r = is_type(T, v, n->type, env);
            return v_bool((n->flags & NF_SELFMUT) ? !r : r);
        }
        return cast_value(T, v, n->type->name);
    }
    case N_PIPE: {
        Value left = eval(T, n->a, env);
        CHECK(T);
        AT(T, n);
        if (n->b->kind == N_CALL) return eval_call(T, n->b, env, left, 1);
        {
            Value fn = eval(T, n->b, env);
            CHECK(T);
            return call1(T, fn, left);
        }
    }
    case N_SOME: case N_OK: case N_ERR: {
        Value v = eval(T, n->a, env);
        CHECK(T);
        return box_new(n->kind == N_SOME ? T_SOME : n->kind == N_OK ? T_OK : T_ERR, v);
    }
    case N_PROPAGATE: {
        Value v = eval(T, n->a, env);
        CHECK(T);
        if (v.t == T_ERR || v.t == T_NONE) { T->sig = SIG_RETURN; T->sigval = v; return NONEV; }
        if (v.t == T_OK || v.t == T_SOME) return AS_BOX(v)->v;
        return v;
    }
    case N_AWAIT: case N_REF: case N_DEREF: case N_COMPTIME: return eval(T, n->a, env);
    case N_SIZEOF: {
        const char *t = n->name->name;
        if (!strcmp(t, "i8") || !strcmp(t, "u8") || !strcmp(t, "byte") || !strcmp(t, "bool")) return v_int(1);
        if (!strcmp(t, "i16") || !strcmp(t, "u16")) return v_int(2);
        if (!strcmp(t, "i32") || !strcmp(t, "u32") || !strcmp(t, "f32")) return v_int(4);
        return v_int(8);
    }
    case N_RANGE: {
        Value a = v_int(0), b;
        CHECK(T);
        if (n->a) { a = eval(T, n->a, env); CHECK(T); }
        if (!n->b) return rt_error(T, "open-ended range needs an end value here");
        b = eval(T, n->b, env);
        CHECK(T);
        AT(T, n);
        if (!(a.t == T_INT || a.t == T_BOOL || (a.t == T_FLOAT && a.u.f == floor(a.u.f))) ||
            !(b.t == T_INT || b.t == T_BOOL || (b.t == T_FLOAT && b.u.f == floor(b.u.f))))
            return rt_error_kind(T, "type", "range bounds must be integers, got %s and %s", type_name(a), type_name(b));
        return range_new(num_i(a), num_i(b), 1, (n->flags & NF_INCLUSIVE) != 0);
    }
    case N_COALESCE: {
        Value l = eval(T, n->a, env);
        CHECK(T);
        if (l.t == T_NONE) return eval(T, n->b, env);
        if (l.t == T_SOME) return AS_BOX(l)->v;
        if (l.t == T_ERR) return eval(T, n->b, env);
        if (l.t == T_OK) return AS_BOX(l)->v;
        return l;
    }
    case N_SHELL: AT(T, n); return eval_shell(T, n, env);
    case N_SQL: AT(T, n); return eval_sql(T, n, env);
    case N_BLOCK: {
        Env *be = env_new(env);
        return exec_body(T, n, be);
    }
    case N_MATCH: {
        Value v = eval(T, n->a, env), r;
        int matched;
        CHECK(T);
        r = run_arms(T, &n->l1, v, env, &matched);
        return r;
    }
    case N_IF: {
        Value c = eval(T, n->a, env);
        int i;
        CHECK(T);
        if (truthy(c)) return exec_body(T, n->b, env_new(env));
        for (i = 0; i < n->l1.n; i++) {
            Node *ei = n->l1.items[i];
            c = eval(T, ei->a, env);
            CHECK(T);
            if (truthy(c)) return exec_body(T, ei->b, env_new(env));
        }
        if (n->c) return exec_body(T, n->c, env_new(env));
        return NONEV;
    }
    case N_SPAWN: AT(T, n); return eval_spawn(T, n, env);
    default:
        exec_stmt(T, n, env);
        return NONEV;
    }
}

/* ═══════════════════════════ macros ═══════════════════════════════════ */
static Node *subst(Node *n, Node *mac, Node **args) {
    int i;
    if (!n) return NULL;
    if (n->kind == N_IDENT) {
        for (i = 0; i < mac->nsyms; i++) if (mac->syms[i] == n->name) return node_clone(args[i]);
    }
    n->a = subst(n->a, mac, args);
    n->b = subst(n->b, mac, args);
    n->c = subst(n->c, mac, args);
    n->d = subst(n->d, mac, args);
    for (i = 0; i < n->l1.n; i++) n->l1.items[i] = subst(n->l1.items[i], mac, args);
    for (i = 0; i < n->l2.n; i++) n->l2.items[i] = subst(n->l2.items[i], mac, args);
    for (i = 0; i < n->l3.n; i++) n->l3.items[i] = subst(n->l3.items[i], mac, args);
    return n;
}

typedef struct MacroTab { Node **m; int n; } MacroTab;

static Node *expand(Node *n, MacroTab *mt, int depth) {
    int i;
    if (!n || depth > 200) return n;
    n->a = expand(n->a, mt, depth + 1);
    n->b = expand(n->b, mt, depth + 1);
    n->c = expand(n->c, mt, depth + 1);
    n->d = expand(n->d, mt, depth + 1);
    for (i = 0; i < n->l1.n; i++) n->l1.items[i] = expand(n->l1.items[i], mt, depth + 1);
    for (i = 0; i < n->l2.n; i++) n->l2.items[i] = expand(n->l2.items[i], mt, depth + 1);
    for (i = 0; i < n->l3.n; i++) n->l3.items[i] = expand(n->l3.items[i], mt, depth + 1);
    if (n->kind == N_CALL && n->a->kind == N_IDENT) {
        for (i = 0; i < mt->n; i++) {
            Node *mac = mt->m[i];
            if (mac->name == n->a->name && mac->nsyms == n->l1.n) {
                Node *body = node_clone(mac->a);
                body = subst(body, mac, n->l1.items);
                if (body->l1.n == 1 && body->l1.items[0]->kind == N_EXPR) {
                    Node *e = body->l1.items[0]->a;
                    e->flags |= NF_PAREN;
                    return expand(e, mt, depth + 1);
                }
                return expand(body, mt, depth + 1);
            }
        }
    }
    return n;
}

void interp_expand_macros(Interp *I, Program *p) {
    MacroTab mt;
    int i;
    (void)I;
    mt.m = NULL;
    mt.n = 0;
    for (i = 0; i < p->root->l1.n; i++) {
        Node *s = p->root->l1.items[i];
        if (s->kind == N_MACRO) {
            mt.m = (Node **)realloc(mt.m, sizeof(Node *) * (size_t)(mt.n + 1));
            mt.m[mt.n++] = s;
        }
    }
    if (!mt.n) return;
    for (i = 0; i < p->root->l1.n; i++) {
        if (p->root->l1.items[i]->kind != N_MACRO) p->root->l1.items[i] = expand(p->root->l1.items[i], &mt, 0);
    }
    free(mt.m);
}

/* ═══════════════════════════ program execution ════════════════════════ */
Ctx *ctx_new(Interp *I, WThread *th) {
    Ctx *T = (Ctx *)gc_alloc(sizeof(Ctx), GC_SCAN);
    T->I = I;
    T->th = th;
    T->file = I->file;
    T->line = 0;
    return T;
}

static int is_hoistable(int k) { return k == N_FN || k == N_CLASS || k == N_STRUCT || k == N_ENUM || k == N_INTERFACE || k == N_ACTOR; }

int interp_run(Ctx *T, Program *p, Env *env) {
    int i;
    Node *root = p->root;
    Defer *saved = T->defers;
    syms_init();
    if (!env) env = T->I->globals;
    T->defers = NULL;
    /* hoist function declarations so they can be called before their definition */
    for (i = 0; i < root->l1.n; i++) {
        Node *s = root->l1.items[i];
        if (s->kind == N_FN) exec_stmt(T, s, env);
    }
    for (i = 0; i < root->l1.n; i++) {
        Node *s = root->l1.items[i];
        if (s->kind == N_FN) continue;
        exec_stmt(T, s, env);
        if (T->sig) break;
    }
    if (T->sig == SIG_RETURN) { T->sig = SIG_NONE; }
    if (T->sig == SIG_BREAK || T->sig == SIG_CONTINUE) { T->sig = SIG_NONE; rt_error(T, "'break' or 'continue' outside of a loop"); }
    if (T->defers) run_defers(T, T->defers);
    T->defers = saved;
    (void)is_hoistable;
    return T->sig == SIG_NONE ? 0 : -1;
}

Value interp_eval_repl(Ctx *T, Program *p, int *has_value) {
    int i;
    Node *root = p->root;
    Value last = v_none();
    syms_init();
    *has_value = 0;
    for (i = 0; i < root->l1.n; i++) {
        Node *s = root->l1.items[i];
        if (i == root->l1.n - 1 && s->kind == N_EXPR) {
            last = eval(T, s->a, T->I->globals);
            if (!T->sig) *has_value = 1;
        } else exec_stmt(T, s, T->I->globals);
        if (T->sig) break;
    }
    if (T->sig == SIG_RETURN) { T->sig = SIG_NONE; last = T->sigval; *has_value = 1; }
    if (T->defers) { run_defers(T, T->defers); T->defers = NULL; }
    return last;
}

/* ═══════════════════════════ error rendering ══════════════════════════ */
static const char *src_line(Interp *I, const char *file, int line, size_t *len) {
    /* only the main program's source is kept line-indexed */
    if (!I->source || !file || !I->file || strcmp(file, I->file) != 0) return NULL;
    if (line < 1 || line > I->nsrc_lines) return NULL;
    {
        const char *s = I->src_lines[line - 1];
        const char *e = strchr(s, '\n');
        *len = e ? (size_t)(e - s) : strlen(s);
        if (*len && s[*len - 1] == '\r') (*len)--;
        return s;
    }
}

void interp_error_text(Ctx *T, SB *sb, int color) {
    const char *kind = T->sig == SIG_PANIC ? "panic" : "error";
    const char *red = color ? "\033[31m" : "", *bold = color ? "\033[1m" : "", *dim = color ? "\033[2m" : "", *rst = color ? "\033[0m" : "";
    size_t len;
    const char *line;
    int i;
    if (T->sig == SIG_PANIC) sb_printf(sb, "%s%spanic%s: %s\n", bold, red, rst, cstr(T->errmsg));
    else sb_printf(sb, "%s%s%s%s[%s]: %s\n", bold, red, kind, rst, T->errkind ? T->errkind : "runtime", cstr(T->errmsg));
    if (T->errfile && T->errline) {
        sb_printf(sb, "  %s-->%s %s:%d:%d\n", dim, rst, T->errfile, T->errline, T->errcol ? T->errcol : 1);
        line = src_line(T->I, T->errfile, T->errline, &len);
        if (line) {
            int k;
            sb_printf(sb, "%s%5d |%s ", dim, T->errline, rst);
            sb_put(sb, line, len);
            sb_putc(sb, '\n');
            if (T->errcol > 0) {
                sb_printf(sb, "%s      |%s ", dim, rst);
                for (k = 1; k < T->errcol && (size_t)(k - 1) < len; k++) sb_putc(sb, line[k - 1] == '\t' ? '\t' : ' ');
                sb_printf(sb, "%s^%s\n", red, rst);
            }
        }
    }
    if (T->ntrace > 0) {
        int shown = 0;
        sb_printf(sb, "%sstack (most recent call last):%s\n", dim, rst);
        for (i = 0; i < T->ntrace && i < MAX_TRACE; i++) {
            if (T->ntrace > 12 && i >= 5 && i < T->ntrace - 5) { if (!shown) { sb_printf(sb, "    ... %d more frames ...\n", T->ntrace - 10); shown = 1; } continue; }
            sb_printf(sb, "    %s() called at %s:%d\n", T->trace[i].fn, T->trace[i].file ? T->trace[i].file : "?", T->trace[i].line);
        }
    }
}

void interp_print_error(Ctx *T, FILE *f, int color) {
    SB sb;
    sb_init(&sb);
    interp_error_text(T, &sb, color);
    fwrite(sb.buf, 1, sb.len, f);
    fflush(f);
    sb_free(&sb);
}

char *interp_error_json(Ctx *T) {
    SB sb;
    int i;
    size_t len;
    const char *line;
    sb_init(&sb);
    sb_puts(&sb, "{\"kind\":");
    json_escape(&sb, T->sig == SIG_PANIC ? "panic" : (T->errkind ? T->errkind : "runtime"), (size_t)-1);
    sb_puts(&sb, ",\"message\":");
    json_escape(&sb, cstr(T->errmsg), (size_t)-1);
    sb_puts(&sb, ",\"file\":");
    json_escape(&sb, T->errfile ? T->errfile : "", (size_t)-1);
    sb_printf(&sb, ",\"line\":%d,\"col\":%d", T->errline, T->errcol);
    line = src_line(T->I, T->errfile, T->errline, &len);
    if (line) { sb_puts(&sb, ",\"source\":"); json_escape(&sb, line, len); }
    sb_puts(&sb, ",\"stack\":[");
    for (i = 0; i < T->ntrace && i < MAX_TRACE; i++) {
        if (i) sb_putc(&sb, ',');
        sb_puts(&sb, "{\"fn\":");
        json_escape(&sb, T->trace[i].fn, (size_t)-1);
        sb_puts(&sb, ",\"file\":");
        json_escape(&sb, T->trace[i].file ? T->trace[i].file : "", (size_t)-1);
        sb_printf(&sb, ",\"line\":%d}", T->trace[i].line);
    }
    sb_puts(&sb, "]}");
    return sb_take(&sb);
}

/* ═══════════════════════════ interpreter setup ════════════════════════ */
Interp *interp_new(const char *file, const char *source, Policy *pol) {
    Interp *I = (Interp *)gc_alloc(sizeof(Interp), GC_SCAN);
    syms_init();
    I->file = file;
    I->policy = pol;
    I->max_depth = 3000;
    I->modules = map_new();
    I->macros = map_new();
    I->argv = list_new(4);
    I->dbs = map_new();
    I->out.f = stdout;
    I->err.f = stderr;
    plat_mutex_init(&I->out_lock);
    if (source) {
        int n = 1, cap = 64;
        const char *s;
        I->source = wk_strdup(source);
        I->src_lines = (char **)malloc(sizeof(char *) * (size_t)cap);
        I->src_lines[0] = I->source;
        for (s = I->source; *s; s++) {
            if (*s == '\n') {
                if (n == cap) { cap *= 2; I->src_lines = (char **)realloc(I->src_lines, sizeof(char *) * (size_t)cap); }
                I->src_lines[n++] = (char *)s + 1;
            }
        }
        I->nsrc_lines = n;
    }
    {
        uint64_t seed;
        plat_random_bytes(&seed, sizeof seed);
        rng_seed(I, seed);
    }
    I->builtins = env_new(NULL);
    I->globals = env_new(I->builtins);
    builtins_install(I);
    return I;
}

void interp_set_args(Interp *I, int argc, char **argv) {
    int i;
    I->argv = list_new(argc + 1);
    for (i = 0; i < argc; i++) list_push(I->argv, str_c(argv[i]));
}

/* ═══════════════════════════ policy ═══════════════════════════════════ */
int policy_check(Ctx *T, const char *cap, const char *detail) {
    Policy *p = T->I->policy;
    int allowed = 1;
    if (!p) return 0;
    if (!strcmp(cap, "shell")) allowed = !p->sandbox || p->allow_shell;
    else if (!strcmp(cap, "net")) allowed = !p->sandbox || p->allow_net;
    else if (!strcmp(cap, "ffi")) allowed = !p->sandbox || p->allow_ffi;
    else if (!strcmp(cap, "env")) allowed = !p->sandbox || p->allow_env;
    else if (!strcmp(cap, "threads")) allowed = 1;
    if (allowed) return 0;
    if (p->embedded)
        rt_error_kind(T, "permission", "%s access is denied by the sandbox (%s); the app has not enabled it (allow_%s)",
                      cap, detail && *detail ? detail : cap, cap);
    else
        rt_error_kind(T, "permission", "%s access is denied by the sandbox (%s); re-run with --allow-%s to permit it",
                      cap, detail && *detail ? detail : cap, cap);
    return -1;
}

static int path_under(const char *path, const char *prefix) {
    size_t n = strlen(prefix);
#ifdef _WIN32
    if (_strnicmp(path, prefix, n) != 0) return 0;
#else
    if (strncmp(path, prefix, n) != 0) return 0;
#endif
    return path[n] == 0 || path[n] == '/' || path[n] == '\\' || (n && (prefix[n - 1] == '/' || prefix[n - 1] == '\\'));
}

/* is real (a resolved path) inside one of the allowed directories? Directories are compared both as
   given and resolved, so symlinked prefixes match (macOS: /var and /tmp live under /private) */
static int under_any(const char *real, char **list, int n) {
    int i;
    for (i = 0; i < n; i++) {
        char *rp;
        int ok;
        if (path_under(real, list[i])) return 1;
        rp = plat_realpath(list[i]);
        ok = rp && path_under(real, rp);
        free(rp);
        if (ok) return 1;
    }
    return 0;
}

int policy_path(Ctx *T, const char *path, int write) {
    Policy *p = T->I->policy;
    char *real;
    int i, ok = 0;
    char **list;
    int nlist;
    (void)i;
    if (!p || !p->sandbox) return 0;
    if (write && p->allow_write && !p->nwrite) return 0;
    if (!write && (p->allow_read || p->allow_write) && !p->nread && !p->nwrite) return 0;
    list = write ? p->write_paths : p->read_paths;
    nlist = write ? p->nwrite : p->nread;
    real = plat_realpath(path);
    ok = under_any(real, list, nlist);
    if (!ok && !write) ok = under_any(real, p->write_paths, p->nwrite);
    if (!ok && p->embedded)
        rt_error_kind(T, "permission", "%s access to '%s' is denied by the sandbox; it is outside the folders the app allows",
                      write ? "write" : "read", real);
    else if (!ok) rt_error_kind(T, "permission", "%s access to '%s' is denied by the sandbox; allow it with --allow-%s=%s",
                                write ? "write" : "read", real, write ? "write" : "read", real);
    free(real);
    return ok ? 0 : -1;
}

/* ═══════════════════════════ output ═══════════════════════════════════ */
void sink_write(Interp *I, int err, const char *s, size_t n) {
    Sink *k = err ? &I->err : &I->out;
    if (k->limit && k->written + n > k->limit) {
        size_t room = k->limit > k->written ? k->limit - k->written : 0;
        if (!k->truncated) {
            k->truncated = 1;
            if (room) { if (k->f) fwrite(s, 1, room, k->f); else sb_put(k->buf, s, room); }
            k->written = k->limit;
        }
        return;
    }
    k->written += n;
    if (k->cb) k->cb(k->cb_ud, err, s, n);
    if (k->f) fwrite(s, 1, n, k->f);
    else if (k->buf) sb_put(k->buf, s, n);
}

/* ═══════════════════════════ rng (xoshiro256**) ═══════════════════════ */
static uint64_t rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }
uint64_t rng_next(Interp *I) {
    uint64_t *s = I->rng, r = rotl(s[1] * 5, 7) * 9, t = s[1] << 17;
    s[2] ^= s[0]; s[3] ^= s[1]; s[1] ^= s[2]; s[0] ^= s[3]; s[2] ^= t; s[3] = rotl(s[3], 45);
    return r;
}
double rng_float(Interp *I) { return (double)(rng_next(I) >> 11) * (1.0 / 9007199254740992.0); }
void rng_seed(Interp *I, uint64_t seed) {
    int i;
    for (i = 0; i < 4; i++) {
        uint64_t z = (seed += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        I->rng[i] = z ^ (z >> 31);
    }
}
