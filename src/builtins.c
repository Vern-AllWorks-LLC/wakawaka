/* builtins.c — global functions, methods on built-in types, channels. */
#include "waka.h"
#include <math.h>
#include <ctype.h>

int wk_parse_int(const char *s, int64_t *out, int base);
int wk_parse_float(const char *s, double *out);
void wk_put_utf8(SB *b, uint32_t cp);

/* ═══════════════════════════ argument helpers ═════════════════════════ */

int64_t arg_int(Ctx *T, Args *a, int i, const char *kwname, int64_t def) {
    Value v;
    if (!arg_present(a, i, kwname)) return def;
    v = argn(a, i, kwname);
    if (v.t == T_NONE) return def;
    if (v.t == T_INT || v.t == T_BOOL) return v.u.i;
    if (v.t == T_FLOAT) return (int64_t)v.u.f;
    rt_error_kind(T, "type", "expected an int argument, got %s", type_name(v));
    return def;
}
double arg_float(Ctx *T, Args *a, int i, const char *kwname, double def) {
    Value v;
    if (!arg_present(a, i, kwname)) return def;
    v = argn(a, i, kwname);
    if (v.t == T_NONE) return def;
    if (IS_NUM(v)) return num_f(v);
    if (v.t == T_DUAL) return AS_DUAL(v)->val;
    rt_error_kind(T, "type", "expected a number argument, got %s", type_name(v));
    return def;
}
const char *arg_str(Ctx *T, Args *a, int i, const char *kwname, const char *def) {
    Value v;
    if (!arg_present(a, i, kwname)) return def;
    v = argn(a, i, kwname);
    if (v.t == T_NONE) return def;
    if (v.t == T_STR) return AS_STR(v)->data;
    v = to_str(T, v);
    return AS_STR(v)->data;
}
Value want_list(Ctx *T, Value v, const char *what) {
    if (v.t == T_LIST) return v;
    if (v.t == T_TUPLE || v.t == T_RANGE || v.t == T_STR || v.t == T_MAP || v.t == T_TENSOR || v.t == T_NATIVE || v.t == T_INST || v.t == T_SOME || v.t == T_NONE) {
        Value l = iter_to_list(T, v);
        if (!T->sig) return l;
        T->sig = SIG_NONE;
    }
    rt_error_kind(T, "type", "%s expects a list, got %s", what, type_name(v));
    return v_none();
}

/* ═══════════════════════════ deep copy ════════════════════════════════ */
Value deep_copy(Ctx *T, Value v) {
    int64_t i;
    switch (v.t) {
    case T_LIST: {
        Value o = list_new(AS_LIST(v)->len);
        for (i = 0; i < AS_LIST(v)->len; i++) list_push(o, deep_copy(T, AS_LIST(v)->items[i]));
        return o;
    }
    case T_TUPLE: {
        Value o = tuple_new(AS_TUPLE(v)->len);
        for (i = 0; i < AS_TUPLE(v)->len; i++) AS_TUPLE(o)->items[i] = deep_copy(T, AS_TUPLE(v)->items[i]);
        return o;
    }
    case T_MAP: {
        Value o = map_new(), k, x;
        int64_t pos = 0;
        while (map_iter(v, &pos, &k, &x)) map_set(T, o, k, deep_copy(T, x));
        return o;
    }
    case T_SOME: case T_OK: case T_ERR: return box_new(v.t, deep_copy(T, AS_BOX(v)->v));
    case T_INST: {
        Inst *in = AS_INST(v), *o;
        int k;
        if (in->mailbox) return v;
        o = (Inst *)gc_alloc(sizeof(Inst), GC_SCAN);
        *o = *in;
        o->fields = (Slot *)gc_alloc(sizeof(Slot) * (size_t)(in->cap ? in->cap : 1), GC_SCAN);
        o->cap = in->cap ? in->cap : 1;
        for (k = 0; k < in->n; k++) { o->fields[k] = in->fields[k]; o->fields[k].v = deep_copy(T, in->fields[k].v); }
        return v_obj(T_INST, o);
    }
    case T_TENSOR: {
        Tensor *t = AS_TENSOR(v);
        Value o = tensor_new(t->ndim, t->shape);
        memcpy(AS_TENSOR(o)->data, t->data, sizeof(double) * (size_t)t->size);
        return o;
    }
    default: return v;
    }
}

/* ═══════════════════════════ channels ═════════════════════════════════ */
Chan *chan_make(int64_t cap) {
    Chan *c = (Chan *)gc_alloc_fin(sizeof(Chan), GC_SCAN, FIN_CHAN);
    plat_mutex_init(&c->m);
    plat_cond_init(&c->c);
    c->bounded = cap > 0 ? cap : 0;
    c->cap = cap > 0 ? cap : 16;
    c->buf = (Value *)gc_alloc(sizeof(Value) * (size_t)c->cap, GC_SCAN);
    return c;
}

static void chan_grow(Chan *c) {
    int64_t nc = c->cap * 2, i;
    Value *nb = (Value *)gc_alloc(sizeof(Value) * (size_t)nc, GC_SCAN);
    for (i = 0; i < c->count; i++) nb[i] = c->buf[(c->head + i) % c->cap];
    c->buf = nb;
    c->cap = nc;
    c->head = 0;
}

int chan_send(Ctx *T, Chan *c, Value v) {
    for (;;) {
        plat_mutex_lock(&c->m);
        if (c->closed) { plat_mutex_unlock(&c->m); rt_error(T, "send on a closed channel"); return -1; }
        if (!c->bounded || c->count < c->bounded) {
            if (c->count == c->cap) chan_grow(c);
            c->buf[(c->head + c->count) % c->cap] = v;
            c->count++;
            plat_cond_broadcast(&c->c);
            plat_mutex_unlock(&c->m);
            return 0;
        }
        plat_mutex_unlock(&c->m);
        BLOCKING_BEGIN(T);
        plat_mutex_lock(&c->m);
        while (c->bounded && c->count >= c->bounded && !c->closed) plat_cond_timedwait(&c->c, &c->m, 0.25);
        plat_mutex_unlock(&c->m);
        BLOCKING_END(T);
        interp_tick(T);
        if (T->sig) return -1;
    }
}

/* timeout < 0: block forever; returns 1 with *out set, 0 on timeout/closed */
int chan_recv(Ctx *T, Chan *c, double timeout, Value *out) {
    double deadline = timeout >= 0 ? plat_monotonic() + timeout : 0;
    for (;;) {
        plat_mutex_lock(&c->m);
        if (c->count > 0) {
            *out = c->buf[c->head];
            c->buf[c->head] = v_none();
            c->head = (c->head + 1) % c->cap;
            c->count--;
            plat_cond_broadcast(&c->c);
            plat_mutex_unlock(&c->m);
            return 1;
        }
        if (c->closed) { plat_mutex_unlock(&c->m); *out = v_none(); return 0; }
        plat_mutex_unlock(&c->m);
        if (timeout >= 0 && plat_monotonic() >= deadline) { *out = v_none(); return 0; }
        BLOCKING_BEGIN(T);
        plat_mutex_lock(&c->m);
        while (c->count == 0 && !c->closed) {
            double wait = 0.25;
            if (timeout >= 0) {
                double left = deadline - plat_monotonic();
                if (left <= 0) break;
                if (left < wait) wait = left;
            }
            if (plat_cond_timedwait(&c->c, &c->m, wait)) break;
        }
        plat_mutex_unlock(&c->m);
        BLOCKING_END(T);
        interp_tick(T);
        if (T->sig) return 0;
    }
}

/* ═══════════════════════════ shell module ═════════════════════════════ */
static int last_status;
static Value last_stderr;
void shell_set_last(Interp *I, int status, const char *err, size_t errlen) {
    static int rooted = 0;
    (void)I;
    if (!rooted) { gc_add_root(&last_stderr, sizeof last_stderr); rooted = 1; }
    last_status = status;
    last_stderr = str_new(err ? err : "", err ? errlen : 0);
}

/* ═══════════════════════════ printing builtins ════════════════════════ */
static void print_args(Ctx *T, Args *a, const char *dflt_sep, const char *dflt_end, int err) {
    SB sb;
    int i;
    const char *sep = dflt_sep, *end = dflt_end;
    Value sv = kwarg(a, "sep"), ev = kwarg(a, "end");
    if (sv.t == T_STR) sep = AS_STR(sv)->data;
    if (ev.t == T_STR) end = AS_STR(ev)->data;
    sb_init(&sb);
    for (i = 0; i < a->argc; i++) {
        if (i) sb_puts(&sb, sep);
        value_str(T, a->argv[i], &sb);
        if (T->sig) { sb_free(&sb); return; }
    }
    sb_puts(&sb, end);
    sink_write(T->I, err, sb.buf ? sb.buf : "", sb.len);
    sb_free(&sb);
}
static Value bi_println(Ctx *T, Value self, Args *a) { (void)self; print_args(T, a, " ", "\n", 0); return NONEV; }
static Value bi_print(Ctx *T, Value self, Args *a) {
    (void)self;
    print_args(T, a, " ", "", 0);
    if (T->I->out.f) fflush(T->I->out.f);
    return NONEV;
}
static Value bi_eprintln(Ctx *T, Value self, Args *a) { (void)self; print_args(T, a, " ", "\n", 1); return NONEV; }
static Value bi_eprint(Ctx *T, Value self, Args *a) { (void)self; print_args(T, a, " ", "", 1); return NONEV; }

static Value bi_readln(Ctx *T, Value self, Args *a) {
    SB sb;
    int c;
    (void)self;
    if (a->argc > 0) {
        Value p = to_str(T, a->argv[0]);
        sink_write(T->I, 0, AS_STR(p)->data, (size_t)AS_STR(p)->len);
        if (T->I->out.f) fflush(T->I->out.f);
    }
    sb_init(&sb);
    BLOCKING_BEGIN(T);
    while ((c = fgetc(stdin)) != EOF && c != '\n') sb_putc(&sb, (char)c);
    BLOCKING_END(T);
    if (c == EOF && sb.len == 0) { sb_free(&sb); return NONEV; }
    if (sb.len && sb.buf[sb.len - 1] == '\r') sb.len--;
    return str_from_sb(&sb);
}
static Value bi_readlines(Ctx *T, Value self, Args *a) {
    SB sb;
    int c;
    Value out = list_new(16);
    (void)self; (void)a;
    sb_init(&sb);
    BLOCKING_BEGIN(T);
    while ((c = fgetc(stdin)) != EOF) {
        if (c == '\n') {
            size_t l = sb.len;
            if (l && sb.buf[l - 1] == '\r') l--;
            BLOCKING_END(T);
            list_push(out, str_new(sb.buf ? sb.buf : "", l));
            BLOCKING_BEGIN(T);
            sb.len = 0;
        } else sb_putc(&sb, (char)c);
    }
    BLOCKING_END(T);
    if (sb.len) list_push(out, str_new(sb.buf, sb.len));
    sb_free(&sb);
    return out;
}
static Value bi_readall(Ctx *T, Value self, Args *a) {
    SB sb;
    char buf[8192];
    size_t n;
    (void)self; (void)a;
    sb_init(&sb);
    BLOCKING_BEGIN(T);
    while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) sb_put(&sb, buf, n);
    BLOCKING_END(T);
    return str_from_sb(&sb);
}

/* ═══════════════════════════ conversions ══════════════════════════════ */
static Value bi_int(Ctx *T, Value self, Args *a) {
    Value v = argn(a, 0, NULL);
    int64_t r;
    (void)self;
    if (a->argc == 0) return v_int(0);
    if (v.t == T_INT) return v;
    if (v.t == T_BOOL) return v_int(v.u.i);
    if (v.t == T_FLOAT) {
        if (v.u.f != v.u.f || fabs(v.u.f) >= 9.2233720368547758e18) return NONEV;
        return v_int((int64_t)v.u.f);
    }
    if (v.t == T_STR) {
        int base = (int)arg_int(T, a, 1, "base", 10);
        if (wk_parse_int(AS_STR(v)->data, &r, base) == 0) return v_int(r);
        return NONEV;
    }
    if (v.t == T_DUAL) return v_int((int64_t)AS_DUAL(v)->val);
    return NONEV;
}
static Value bi_float(Ctx *T, Value self, Args *a) {
    Value v = argn(a, 0, NULL);
    double d;
    (void)self; (void)T;
    if (a->argc == 0) return v_float(0);
    if (IS_NUM(v)) return v_float(num_f(v));
    if (v.t == T_DUAL) return v_float(AS_DUAL(v)->val);
    if (v.t == T_STR && wk_parse_float(AS_STR(v)->data, &d) == 0) return v_float(d);
    return NONEV;
}
static Value bi_str(Ctx *T, Value self, Args *a) { (void)self; return a->argc ? to_str(T, a->argv[0]) : str_c(""); }
static Value bi_bool(Ctx *T, Value self, Args *a) { (void)self; (void)T; return v_bool(a->argc ? truthy(a->argv[0]) : 0); }
static Value bi_list(Ctx *T, Value self, Args *a) {
    (void)self;
    if (!a->argc) return list_new(4);
    if (a->argv[0].t == T_LIST) return list_from(AS_LIST(a->argv[0])->items, AS_LIST(a->argv[0])->len);
    if (a->argv[0].t == T_MAP) {
        Value out = list_new(AS_MAP(a->argv[0])->len), k;
        int64_t pos = 0;
        while (map_iter(a->argv[0], &pos, &k, NULL)) list_push(out, k);
        return out;
    }
    {
        Value r = iter_to_list(T, a->argv[0]);
        if (T->sig) { T->sig = SIG_NONE; r = list_new(1); list_push(r, a->argv[0]); }
        return r;
    }
}
static Value bi_tuple(Ctx *T, Value self, Args *a) {
    Value l;
    (void)self;
    if (!a->argc) return tuple_new(0);
    l = iter_to_list(T, a->argv[0]);
    CHECK(T);
    return tuple_from(AS_LIST(l)->items, AS_LIST(l)->len);
}
static Value bi_map_ctor(Ctx *T, Value self, Args *a) {
    Value m = map_new();
    int i;
    (void)self;
    if (a->argc && a->argv[0].t == T_MAP) {
        Value k, v;
        int64_t pos = 0;
        while (map_iter(a->argv[0], &pos, &k, &v)) map_set(T, m, k, v);
    } else if (a->argc) {
        Value l = iter_to_list(T, a->argv[0]);
        int64_t k;
        CHECK(T);
        for (k = 0; k < AS_LIST(l)->len; k++) {
            Value p = AS_LIST(l)->items[k];
            Value *it = p.t == T_LIST ? AS_LIST(p)->items : p.t == T_TUPLE ? AS_TUPLE(p)->items : NULL;
            int64_t n = p.t == T_LIST ? AS_LIST(p)->len : p.t == T_TUPLE ? AS_TUPLE(p)->len : 0;
            if (!it || n != 2) return rt_error_kind(T, "type", "map() needs a list of [key, value] pairs");
            if (map_set(T, m, it[0], it[1]) < 0) return NONEV;
        }
    }
    for (i = 0; i < a->nkw; i++) map_set(T, m, a->kwn[i]->str, a->kwv[i]);
    return m;
}
static Value bi_bytes(Ctx *T, Value self, Args *a) {
    Value v = argn(a, 0, NULL), out;
    int64_t i;
    (void)self;
    if (v.t == T_STR) {
        out = list_new(AS_STR(v)->len);
        for (i = 0; i < AS_STR(v)->len; i++) list_push(out, v_int((unsigned char)AS_STR(v)->data[i]));
        return out;
    }
    return iter_to_list(T, v);
}
static Value bi_chr(Ctx *T, Value self, Args *a) {
    SB sb;
    int64_t c = arg_int(T, a, 0, NULL, 0);
    (void)self;
    CHECK(T);
    if (c < 0 || c > 0x10FFFF) return rt_error_kind(T, "value", "chr() argument %lld out of range", (long long)c);
    sb_init(&sb);
    wk_put_utf8(&sb, (uint32_t)c);
    return str_from_sb(&sb);
}
static int utf8_decode(const unsigned char *s, size_t n, uint32_t *cp) {
    if (n == 0) { *cp = 0; return 0; }
    if (s[0] < 0x80) { *cp = s[0]; return 1; }
    if ((s[0] & 0xE0) == 0xC0 && n >= 2) { *cp = ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F); return 2; }
    if ((s[0] & 0xF0) == 0xE0 && n >= 3) { *cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F); return 3; }
    if ((s[0] & 0xF8) == 0xF0 && n >= 4) { *cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) | ((uint32_t)(s[2] & 0x3F) << 6) | (s[3] & 0x3F); return 4; }
    *cp = s[0];
    return 1;
}
static Value bi_ord(Ctx *T, Value self, Args *a) {
    Value v = argn(a, 0, NULL);
    uint32_t cp;
    (void)self;
    if (v.t != T_STR || AS_STR(v)->len == 0) return rt_error_kind(T, "type", "ord() expects a non-empty string");
    utf8_decode((unsigned char *)AS_STR(v)->data, (size_t)AS_STR(v)->len, &cp);
    return v_int(cp);
}

/* ── type checks ── */
#define TYPECHK(name, cond) static Value name(Ctx *T, Value self, Args *a) { Value v = argn(a, 0, NULL); (void)T; (void)self; return v_bool(cond); }
TYPECHK(bi_isInt, v.t == T_INT)
TYPECHK(bi_isFloat, v.t == T_FLOAT)
TYPECHK(bi_isNum, v.t == T_INT || v.t == T_FLOAT)
TYPECHK(bi_isStr, v.t == T_STR)
TYPECHK(bi_isBool, v.t == T_BOOL)
TYPECHK(bi_isList, v.t == T_LIST)
TYPECHK(bi_isMap, v.t == T_MAP)
TYPECHK(bi_isNone, v.t == T_NONE)
TYPECHK(bi_isSome, v.t == T_SOME)
TYPECHK(bi_isOk, v.t == T_OK)
TYPECHK(bi_isErr, v.t == T_ERR)
TYPECHK(bi_isFn, v.t == T_FUNC || v.t == T_BUILTIN || v.t == T_BOUND || v.t == T_CLASS)

static Value bi_typeof(Ctx *T, Value self, Args *a) {
    Value v = argn(a, 0, NULL);
    (void)self; (void)T;
    if (v.t == T_LIST) return str_c("[]");
    return str_c(type_name(v));
}
static Value bi_type(Ctx *T, Value self, Args *a) { (void)self; (void)T; return str_c(type_name(argn(a, 0, NULL))); }

/* ═══════════════════════════ collections ══════════════════════════════ */
static int64_t value_len(Ctx *T, Value v) {
    switch (v.t) {
    case T_NONE: return 0;
    case T_STR: return str_cplen(AS_STR(v));
    case T_LIST: return AS_LIST(v)->len;
    case T_TUPLE: return AS_TUPLE(v)->len;
    case T_MAP: return AS_MAP(v)->len;
    case T_RANGE: return range_len(AS_RANGE(v));
    case T_TENSOR: return AS_TENSOR(v)->ndim ? AS_TENSOR(v)->shape[0] : AS_TENSOR(v)->size;
    case T_CHAN: return AS_CHAN(v)->count;
    case T_INST: {
        Value r = get_attr(T, v, S_len);
        if (T->sig) return 0;
        if (r.t == T_INT) return r.u.i;
        if (r.t == T_BOUND || r.t == T_FUNC) { r = call0(T, r); if (r.t == T_INT) return r.u.i; }
        break;
    }
    case T_NATIVE: {
        int h = 0;
        Value l = ffi_iter_list(T, v, &h);
        if (h && !T->sig) return AS_LIST(l)->len;
        break;
    }
    default: break;
    }
    rt_error_kind(T, "type", "len() is not supported for %s", type_name(v));
    return 0;
}
static Value bi_len(Ctx *T, Value self, Args *a) { int64_t n; (void)self; n = value_len(T, argn(a, 0, NULL)); CHECK(T); return v_int(n); }

static Value bi_range(Ctx *T, Value self, Args *a) {
    int64_t s = 0, e, st = 1;
    (void)self;
    if (a->argc == 1) e = arg_int(T, a, 0, NULL, 0);
    else { s = arg_int(T, a, 0, NULL, 0); e = arg_int(T, a, 1, NULL, 0); st = arg_int(T, a, 2, "step", 1); }
    CHECK(T);
    if (st == 0) return rt_error_kind(T, "value", "range() step must not be zero");
    return range_new(s, e, st, 0);
}

static Value bi_zip(Ctx *T, Value self, Args *a) {
    Value lists[16], out;
    int i, n = a->argc < 16 ? a->argc : 16;
    int64_t len = INT64_MAX, k;
    (void)self;
    for (i = 0; i < n; i++) {
        lists[i] = iter_to_list(T, a->argv[i]);
        CHECK(T);
        if (AS_LIST(lists[i])->len < len) len = AS_LIST(lists[i])->len;
    }
    if (n == 0) return list_new(0);
    out = list_new(len);
    for (k = 0; k < len; k++) {
        Value row = list_new(n);
        for (i = 0; i < n; i++) list_push(row, AS_LIST(lists[i])->items[k]);
        list_push(out, row);
    }
    return out;
}
static Value bi_enumerate(Ctx *T, Value self, Args *a) {
    Value l = iter_to_list(T, argn(a, 0, NULL)), out;
    int64_t st = arg_int(T, a, 1, "start", 0), k;
    (void)self;
    CHECK(T);
    out = list_new(AS_LIST(l)->len);
    for (k = 0; k < AS_LIST(l)->len; k++) {
        Value pair = list_new(2);
        list_push(pair, v_int(st + k));
        list_push(pair, AS_LIST(l)->items[k]);
        list_push(out, pair);
    }
    return out;
}

static Value list_map_fn(Ctx *T, Value l, Value fn) {
    int64_t k;
    Value out = list_new(AS_LIST(l)->len);
    for (k = 0; k < AS_LIST(l)->len; k++) {
        Value r = call1(T, fn, AS_LIST(l)->items[k]);
        CHECK(T);
        list_push(out, r);
    }
    return out;
}
static Value list_filter_fn(Ctx *T, Value l, Value fn) {
    int64_t k;
    Value out = list_new(4);
    for (k = 0; k < AS_LIST(l)->len; k++) {
        Value x = AS_LIST(l)->items[k], r = call1(T, fn, x);
        CHECK(T);
        if (truthy(r)) list_push(out, x);
    }
    return out;
}
static Value list_reduce_fn(Ctx *T, Value l, Value fn, Value init, int has_init) {
    int64_t k = 0;
    Value acc;
    if (has_init && init.t != T_NONE) acc = init;
    else {
        if (AS_LIST(l)->len == 0) return has_init ? init : NONEV;
        acc = AS_LIST(l)->items[0];
        k = 1;
    }
    for (; k < AS_LIST(l)->len; k++) {
        acc = call2(T, fn, acc, AS_LIST(l)->items[k]);
        CHECK(T);
    }
    return acc;
}
/* map(list, fn) or map(fn, list) */
static void fn_and_list(Ctx *T, Args *a, Value *l, Value *fn, const char *name) {
    Value x = argn(a, 0, NULL), y = argn(a, 1, NULL);
    if (x.t == T_FUNC || x.t == T_BUILTIN || x.t == T_BOUND) { Value t = x; x = y; y = t; }
    *l = want_list(T, x, name);
    *fn = y;
}
static Value bi_map(Ctx *T, Value self, Args *a) { Value l, fn; (void)self; fn_and_list(T, a, &l, &fn, "map()"); CHECK(T); return list_map_fn(T, l, fn); }
static Value bi_filter(Ctx *T, Value self, Args *a) { Value l, fn; (void)self; fn_and_list(T, a, &l, &fn, "filter()"); CHECK(T); return list_filter_fn(T, l, fn); }
static Value bi_reduce(Ctx *T, Value self, Args *a) {
    Value l, fn;
    (void)self;
    fn_and_list(T, a, &l, &fn, "reduce()");
    CHECK(T);
    return list_reduce_fn(T, l, fn, argn(a, 2, "init"), arg_present(a, 2, "init"));
}

/* ── sorting (stable merge sort with optional key and comparator) ── */
typedef struct SortCtx { Ctx *T; Value key; int has_key; Value cmp; int has_cmp; int reverse; } SortCtx;
static int sort_less(SortCtx *sc, Value a, Value b, Value ka, Value kb) {
    Ctx *T = sc->T;
    int ok, c;
    if (T->sig) return 0;
    if (sc->has_cmp) {
        Value r = call2(T, sc->cmp, a, b);
        if (T->sig) return 0;
        c = (int)(r.t == T_BOOL ? (r.u.i ? -1 : 1) : num_f(r) < 0 ? -1 : num_f(r) > 0);
    } else {
        if (ka.t == T_INST && kb.t == T_INST) {
            Value r = binop(T, TK_LT, ka, kb);
            if (T->sig) return 0;
            if (truthy(r)) c = -1;
            else { r = binop(T, TK_LT, kb, ka); if (T->sig) return 0; c = truthy(r) ? 1 : 0; }
        } else {
            c = value_compare(T, ka, kb, &ok);
            if (!ok) return 0;
        }
    }
    return sc->reverse ? c > 0 : c < 0;
}
static void merge_sort(SortCtx *sc, Value *v, Value *k, Value *tv, Value *tk, int64_t n) {
    int64_t mid, i, j, o;
    if (n < 2 || sc->T->sig) return;
    mid = n / 2;
    merge_sort(sc, v, k, tv, tk, mid);
    merge_sort(sc, v + mid, k + mid, tv, tk, n - mid);
    i = 0; j = mid; o = 0;
    while (i < mid && j < n) {
        if (sort_less(sc, v[j], v[i], k[j], k[i])) { tv[o] = v[j]; tk[o++] = k[j++]; }
        else { tv[o] = v[i]; tk[o++] = k[i++]; }
    }
    while (i < mid) { tv[o] = v[i]; tk[o++] = k[i++]; }
    while (j < n) { tv[o] = v[j]; tk[o++] = k[j++]; }
    memcpy(v, tv, sizeof(Value) * (size_t)n);
    memcpy(k, tk, sizeof(Value) * (size_t)n);
}
static Value sort_values(Ctx *T, Value l, Value key, Value cmp, int reverse, int inplace) {
    SortCtx sc;
    int64_t n = AS_LIST(l)->len, i;
    Value *vals, *keys, *tv, *tk;
    sc.T = T; sc.key = key; sc.has_key = key.t != T_NONE; sc.cmp = cmp; sc.has_cmp = cmp.t != T_NONE; sc.reverse = reverse;
    vals = (Value *)gc_alloc(sizeof(Value) * (size_t)(n + 1), GC_SCAN);
    keys = (Value *)gc_alloc(sizeof(Value) * (size_t)(n + 1), GC_SCAN);
    tv = (Value *)gc_alloc(sizeof(Value) * (size_t)(n + 1), GC_SCAN);
    tk = (Value *)gc_alloc(sizeof(Value) * (size_t)(n + 1), GC_SCAN);
    for (i = 0; i < n; i++) {
        vals[i] = AS_LIST(l)->items[i];
        if (sc.has_key) { keys[i] = call1(T, key, vals[i]); CHECK(T); }
        else keys[i] = vals[i];
    }
    merge_sort(&sc, vals, keys, tv, tk, n);
    CHECK(T);
    if (inplace) { memcpy(AS_LIST(l)->items, vals, sizeof(Value) * (size_t)n); return l; }
    return list_from(vals, n);
}
static Value bi_sorted(Ctx *T, Value self, Args *a) {
    Value l = want_list(T, argn(a, 0, NULL), "sorted()");
    Value key = kwarg(a, "key"), cmp = kwarg(a, "cmp");
    (void)self;
    CHECK(T);
    if (a->argc > 1 && key.t == T_NONE) key = a->argv[1];
    return sort_values(T, l, key, cmp, truthy(kwarg(a, "reverse")), 0);
}
static Value bi_reversed(Ctx *T, Value self, Args *a) {
    Value v = argn(a, 0, NULL), l, out;
    int64_t i;
    (void)self;
    if (v.t == T_STR) {
        Value chars = iter_to_list(T, v);
        SB sb;
        sb_init(&sb);
        for (i = AS_LIST(chars)->len - 1; i >= 0; i--) sb_put(&sb, AS_STR(AS_LIST(chars)->items[i])->data, (size_t)AS_STR(AS_LIST(chars)->items[i])->len);
        return str_from_sb(&sb);
    }
    l = want_list(T, v, "reversed()");
    CHECK(T);
    out = list_new(AS_LIST(l)->len);
    for (i = AS_LIST(l)->len - 1; i >= 0; i--) list_push(out, AS_LIST(l)->items[i]);
    return out;
}
static Value any_all(Ctx *T, Args *a, int want_all) {
    Value l = want_list(T, argn(a, 0, NULL), want_all ? "all()" : "any()"), fn = argn(a, 1, NULL);
    int64_t i;
    CHECK(T);
    for (i = 0; i < AS_LIST(l)->len; i++) {
        Value x = AS_LIST(l)->items[i];
        int t;
        if (fn.t != T_NONE) { Value r = call1(T, fn, x); CHECK(T); t = truthy(r); }
        else t = truthy(x);
        if (want_all && !t) return v_bool(0);
        if (!want_all && t) return v_bool(1);
    }
    return v_bool(want_all);
}
static Value bi_any(Ctx *T, Value self, Args *a) { (void)self; return any_all(T, a, 0); }
static Value bi_all(Ctx *T, Value self, Args *a) { (void)self; return any_all(T, a, 1); }

static Value sum_list(Ctx *T, Value l) {
    Value acc = v_int(0);
    int64_t i;
    int is_float = 0;
    double fs = 0, comp = 0;
    for (i = 0; i < AS_LIST(l)->len; i++) {
        Value x = AS_LIST(l)->items[i];
        if (x.t == T_FLOAT || (is_float && IS_NUM(x))) {
            if (!is_float) { is_float = 1; fs = num_f(acc); }
            {   /* Neumaier summation like Python's fsum-lite: keep plain sum for compatibility */
                double y = num_f(x);
                fs += y;
                (void)comp;
            }
            continue;
        }
        if (is_float) { acc = v_float(fs); is_float = 0; }
        acc = binop(T, TK_PLUS, acc, x);
        CHECK(T);
    }
    if (is_float) return v_float(fs);
    return acc;
}
static Value bi_sum(Ctx *T, Value self, Args *a) {
    Value l;
    (void)self;
    if (a->argc == 1 && a->argv[0].t == T_TENSOR) {
        Tensor *t = AS_TENSOR(a->argv[0]);
        double s = 0;
        int64_t i;
        for (i = 0; i < t->size; i++) s += t->data[i];
        return v_float(s);
    }
    l = a->argc > 1 ? list_from(a->argv, a->argc) : want_list(T, argn(a, 0, NULL), "sum()");
    CHECK(T);
    return sum_list(T, l);
}
static Value minmax(Ctx *T, Args *a, int want_max) {
    Value l, best, key = kwarg(a, "key"), bk = v_none();
    int64_t i;
    if (a->argc == 1 && a->argv[0].t == T_TENSOR) {
        Tensor *t = AS_TENSOR(a->argv[0]);
        double b;
        if (!t->size) return rt_error_kind(T, "value", "%s() of an empty tensor", want_max ? "max" : "min");
        b = t->data[0];
        for (i = 1; i < t->size; i++) if (want_max ? t->data[i] > b : t->data[i] < b) b = t->data[i];
        return v_float(b);
    }
    l = a->argc > 1 ? list_from(a->argv, a->argc) : want_list(T, argn(a, 0, NULL), want_max ? "max()" : "min()");
    CHECK(T);
    if (AS_LIST(l)->len == 0) {
        if (has_kw(a, "default")) return kwarg(a, "default");
        return rt_error_kind(T, "value", "%s() of an empty list", want_max ? "max" : "min");
    }
    best = AS_LIST(l)->items[0];
    if (key.t != T_NONE) { bk = call1(T, key, best); CHECK(T); }
    for (i = 1; i < AS_LIST(l)->len; i++) {
        Value x = AS_LIST(l)->items[i], kx = x;
        int ok, c;
        if (key.t != T_NONE) { kx = call1(T, key, x); CHECK(T); }
        c = value_compare(T, kx, key.t != T_NONE ? bk : best, &ok);
        if (!ok) return NONEV;
        if (want_max ? c > 0 : c < 0) { best = x; bk = kx; }
    }
    return best;
}
static Value bi_min(Ctx *T, Value self, Args *a) { (void)self; return minmax(T, a, 0); }
static Value bi_max(Ctx *T, Value self, Args *a) { (void)self; return minmax(T, a, 1); }
static Value bi_abs(Ctx *T, Value self, Args *a) {
    Value v = argn(a, 0, NULL);
    (void)self;
    if (v.t == T_INT || v.t == T_BOOL) { if (v.u.i == INT64_MIN) return rt_error_kind(T, "value", "integer overflow in abs()"); return v_int(v.u.i < 0 ? -v.u.i : v.u.i); }
    if (v.t == T_FLOAT) return v_float(fabs(v.u.f));
    if (v.t == T_TENSOR || v.t == T_DUAL) { Value neg = binop(T, TK_STAR, v, v_float(-1)); (void)neg; }
    return rt_error_kind(T, "type", "abs() expects a number, got %s", type_name(v));
}
static double round_half_even(double x) {
    double r = floor(x + 0.5);
    if (r - x == 0.5 && fmod(r, 2.0) != 0) r -= 1.0;
    return r;
}
static Value bi_round(Ctx *T, Value self, Args *a) {
    Value v = argn(a, 0, NULL);
    int64_t nd = arg_int(T, a, 1, "digits", 0);
    int has_nd = arg_present(a, 1, "digits");
    (void)self;
    CHECK(T);
    if (v.t == T_INT || v.t == T_BOOL) return v_int(v.u.i);
    if (v.t != T_FLOAT) return rt_error_kind(T, "type", "round() expects a number, got %s", type_name(v));
    if (!has_nd) {
        double r = round_half_even(v.u.f);
        if (fabs(r) >= 9.2e18 || r != r) return v_float(r);
        return v_int((int64_t)r);
    } else {
        /* use decimal string rounding to avoid binary artefacts */
        char buf[64];
        double r;
        if (nd > 15) return v;
        if (nd < 0) { double p = pow(10.0, (double)-nd); return v_float(round_half_even(v.u.f / p) * p); }
        snprintf(buf, sizeof buf, "%.*f", (int)nd, v.u.f);
        r = strtod(buf, NULL);
        return v_float(r);
    }
}
static Value bi_pow(Ctx *T, Value self, Args *a) { (void)self; return binop(T, TK_STARSTAR, argn(a, 0, NULL), argn(a, 1, NULL)); }
static Value bi_divmod(Ctx *T, Value self, Args *a) {
    Value q = binop(T, TK_SLASH, argn(a, 0, NULL), argn(a, 1, NULL)), r, items[2];
    (void)self;
    CHECK(T);
    if (q.t == T_FLOAT) q = v_float(floor(q.u.f));
    r = binop(T, TK_PERCENT, argn(a, 0, NULL), argn(a, 1, NULL));
    CHECK(T);
    items[0] = q; items[1] = r;
    return tuple_from(items, 2);
}

/* ── misc ── */
static Value bi_exit(Ctx *T, Value self, Args *a) {
    (void)self;
    T->sig = SIG_EXIT;
    T->sigval = v_int(arg_int(T, a, 0, "code", 0));
    return NONEV;
}
static Value bi_panic(Ctx *T, Value self, Args *a) {
    Value m = a->argc ? to_str(T, a->argv[0]) : str_c("explicit panic");
    (void)self;
    return rt_panic(T, "%s", AS_STR(m)->data);
}
static Value bi_assert(Ctx *T, Value self, Args *a) {
    (void)self;
    if (!truthy(argn(a, 0, NULL))) {
        Value m = arg_present(a, 1, "msg") ? to_str(T, argn(a, 1, "msg")) : str_c("assertion failed");
        return rt_panic(T, "%s", AS_STR(m)->data);
    }
    return NONEV;
}
static Value bi_assertEq(Ctx *T, Value self, Args *a) {
    Value x = argn(a, 0, NULL), y = argn(a, 1, NULL);
    (void)self;
    if (!value_equal(x, y)) {
        SB sb;
        Value m;
        sb_init(&sb);
        if (arg_present(a, 2, "msg")) { value_str(T, argn(a, 2, "msg"), &sb); sb_puts(&sb, ": "); }
        sb_puts(&sb, "assertion failed: ");
        value_repr(T, x, &sb);
        sb_puts(&sb, " != ");
        value_repr(T, y, &sb);
        m = str_from_sb(&sb);
        return rt_panic(T, "%s", AS_STR(m)->data);
    }
    return NONEV;
}
static Value bi_copy(Ctx *T, Value self, Args *a) { (void)self; return deep_copy(T, argn(a, 0, NULL)); }
static Value bi_id(Ctx *T, Value self, Args *a) {
    Value v = argn(a, 0, NULL);
    (void)self; (void)T;
    if (v.t <= T_FLOAT) return v_int(v.u.i);
    return v_int((int64_t)(uintptr_t)v.u.p);
}
static Value bi_hash(Ctx *T, Value self, Args *a) {
    int ok;
    uint64_t h = value_hash(argn(a, 0, NULL), &ok);
    (void)self;
    if (!ok) return rt_error_kind(T, "type", "unhashable type %s", type_name(argn(a, 0, NULL)));
    return v_int((int64_t)(h >> 1));
}
static Value bi_repr(Ctx *T, Value self, Args *a) {
    SB sb;
    (void)self;
    sb_init(&sb);
    value_repr(T, argn(a, 0, NULL), &sb);
    return str_from_sb(&sb);
}
static Value bi_sleep(Ctx *T, Value self, Args *a) {
    double s = arg_float(T, a, 0, "seconds", 0);
    double end;
    (void)self;
    CHECK(T);
    if (T->I->out.f) fflush(T->I->out.f);
    end = plat_monotonic() + s;
    while (!T->sig) {
        double left = end - plat_monotonic();
        if (left <= 0) break;
        BLOCKING_BEGIN(T);
        plat_sleep(left > 0.2 ? 0.2 : left);
        BLOCKING_END(T);
        interp_tick(T);
    }
    return NONEV;
}
static Value bi_format(Ctx *T, Value self, Args *a) {
    SB sb;
    const char *spec = arg_str(T, a, 1, "spec", "");
    (void)self;
    CHECK(T);
    sb_init(&sb);
    if (format_spec(T, argn(a, 0, NULL), spec, strlen(spec), &sb) < 0) { sb_free(&sb); return NONEV; }
    return str_from_sb(&sb);
}
static Value bi_chan(Ctx *T, Value self, Args *a) {
    (void)self;
    return v_obj(T_CHAN, chan_make(arg_int(T, a, 0, "cap", 0)));
}
static Value bi_recv(Ctx *T, Value self, Args *a) {
    Value ch = argn(a, 0, NULL), out;
    double to = arg_float(T, a, 1, "timeout", -1);
    (void)self;
    if (ch.t != T_CHAN) return rt_error_kind(T, "type", "recv() expects a channel, got %s", type_name(ch));
    if (!chan_recv(T, AS_CHAN(ch), to, &out)) return NONEV;
    return out;
}
static Value bi_send(Ctx *T, Value self, Args *a) {
    Value ch = argn(a, 0, NULL);
    (void)self;
    if (ch.t != T_CHAN) return rt_error_kind(T, "type", "send() expects a channel, got %s", type_name(ch));
    chan_send(T, AS_CHAN(ch), argn(a, 1, NULL));
    return NONEV;
}
static Value bi_some(Ctx *T, Value self, Args *a) { (void)self; (void)T; return box_new(T_SOME, argn(a, 0, NULL)); }
static Value bi_ok(Ctx *T, Value self, Args *a) { (void)self; (void)T; return box_new(T_OK, argn(a, 0, NULL)); }
static Value bi_err(Ctx *T, Value self, Args *a) { (void)self; (void)T; return box_new(T_ERR, argn(a, 0, NULL)); }

/* shell.run(cmd, input:, timeout:) -> {code, stdout, stderr} */
static Value sh_run(Ctx *T, Value self, Args *a) {
    const char *cmd = arg_str(T, a, 0, "cmd", NULL), *input = arg_str(T, a, 1, "input", NULL);
    double to = arg_float(T, a, 2, "timeout", 0);
    plat_proc_result r;
    Value m;
    (void)self;
    CHECK(T);
    if (!cmd) return rt_error_kind(T, "type", "shell.run() needs a command string");
    if (policy_check(T, "shell", cmd) < 0) return NONEV;
    if (T->I->policy && T->I->policy->timeout > 0 && (to <= 0 || to > T->I->policy->timeout)) to = T->I->policy->timeout;
    fflush(stdout);
    BLOCKING_BEGIN(T);
    plat_run(NULL, cmd, input, input ? strlen(input) : 0, to, 0, 0, &r);
    BLOCKING_END(T);
    m = map_new();
    map_set_c(m, "code", v_int(r.status));
    map_set_c(m, "stdout", str_new(r.out, r.outlen));
    map_set_c(m, "stderr", str_new(r.err, r.errlen));
    map_set_c(m, "timedOut", v_bool(r.timed_out));
    map_set_c(m, "ok", v_bool(r.status == 0));
    shell_set_last(T->I, r.status, r.err, r.errlen);
    plat_proc_result_free(&r);
    return m;
}
static Value sh_status(Ctx *T, Value self, Args *a) { (void)T; (void)self; (void)a; return v_int(last_status); }
static Value sh_stderr(Ctx *T, Value self, Args *a) { (void)T; (void)self; (void)a; return last_stderr.t == T_STR ? last_stderr : str_c(""); }
static Value sh_quote(Ctx *T, Value self, Args *a) {
    const char *s = arg_str(T, a, 0, NULL, "");
    SB sb;
    size_t i;
    (void)self;
    sb_init(&sb);
    sb_putc(&sb, '\'');
    for (i = 0; s[i]; i++) { if (s[i] == '\'') sb_puts(&sb, "'\\''"); else sb_putc(&sb, s[i]); }
    sb_putc(&sb, '\'');
    return str_from_sb(&sb);
}
static Value sh_which(Ctx *T, Value self, Args *a) {
    char *p = plat_which(arg_str(T, a, 0, NULL, ""));
    Value r;
    (void)self;
    if (!p) return NONEV;
    r = str_c(p);
    free(p);
    return r;
}

/* ═══════════════════════════ string methods ═══════════════════════════ */
#define SELFS (AS_STR(self))
static Value s_len(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_int(str_cplen(SELFS)); }
static Value s_byteLen(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_int(SELFS->len); }
static Value s_upper(Ctx *T, Value self, Args *a) {
    Value r = str_new(SELFS->data, (size_t)SELFS->len);
    int64_t i;
    (void)T; (void)a;
    for (i = 0; i < AS_STR(r)->len; i++) AS_STR(r)->data[i] = (char)toupper((unsigned char)AS_STR(r)->data[i]);
    return r;
}
static Value s_lower(Ctx *T, Value self, Args *a) {
    Value r = str_new(SELFS->data, (size_t)SELFS->len);
    int64_t i;
    (void)T; (void)a;
    for (i = 0; i < AS_STR(r)->len; i++) AS_STR(r)->data[i] = (char)tolower((unsigned char)AS_STR(r)->data[i]);
    return r;
}
static int is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }
static Value trim_impl(Value self, int left, int right, const char *chars) {
    int64_t s = 0, e = SELFS->len;
    if (chars) {
        while (left && s < e && strchr(chars, SELFS->data[s])) s++;
        while (right && e > s && strchr(chars, SELFS->data[e - 1])) e--;
    } else {
        while (left && s < e && is_ws(SELFS->data[s])) s++;
        while (right && e > s && is_ws(SELFS->data[e - 1])) e--;
    }
    if (s == 0 && e == SELFS->len) return self;
    return str_new(SELFS->data + s, (size_t)(e - s));
}
static Value s_trim(Ctx *T, Value self, Args *a) { return trim_impl(self, 1, 1, arg_str(T, a, 0, "chars", NULL)); }
static Value s_trimStart(Ctx *T, Value self, Args *a) { return trim_impl(self, 1, 0, arg_str(T, a, 0, "chars", NULL)); }
static Value s_trimEnd(Ctx *T, Value self, Args *a) { return trim_impl(self, 0, 1, arg_str(T, a, 0, "chars", NULL)); }
static int64_t find_sub(Str *h, const char *n, size_t nl, int64_t from) {
    int64_t i;
    if (nl == 0) return from <= h->len ? from : -1;
    for (i = from; i + (int64_t)nl <= h->len; i++) if (h->data[i] == n[0] && !memcmp(h->data + i, n, nl)) return i;
    return -1;
}
static int64_t byte_to_cp(Str *s, int64_t b) {
    int64_t i, c = 0;
    for (i = 0; i < b && i < s->len; i++) if (((unsigned char)s->data[i] & 0xC0) != 0x80) c++;
    return c;
}
static Value s_split(Ctx *T, Value self, Args *a) {
    Value out = list_new(8);
    int64_t limit = arg_int(T, a, 1, "limit", -1), count = 0;
    Value sepv = argn(a, 0, "sep");
    CHECK(T);
    if (sepv.t == T_NONE) {
        int64_t i = 0, n = SELFS->len;
        while (i < n) {
            int64_t s;
            while (i < n && is_ws(SELFS->data[i])) i++;
            if (i >= n) break;
            if (limit >= 0 && count >= limit) {
                int64_t e = n;
                while (e > i && is_ws(SELFS->data[e - 1])) e--;
                list_push(out, str_new(SELFS->data + i, (size_t)(e - i)));
                break;
            }
            s = i;
            while (i < n && !is_ws(SELFS->data[i])) i++;
            list_push(out, str_new(SELFS->data + s, (size_t)(i - s)));
            count++;
        }
        return out;
    }
    if (sepv.t != T_STR) return rt_error_kind(T, "type", "split() separator must be a string");
    if (AS_STR(sepv)->len == 0) return iter_to_list(T, self);
    {
        int64_t pos = 0, f;
        Str *sep = AS_STR(sepv);
        while ((f = find_sub(SELFS, sep->data, (size_t)sep->len, pos)) >= 0 && (limit < 0 || count < limit)) {
            list_push(out, str_new(SELFS->data + pos, (size_t)(f - pos)));
            pos = f + sep->len;
            count++;
        }
        list_push(out, str_new(SELFS->data + pos, (size_t)(SELFS->len - pos)));
    }
    return out;
}
static Value s_startsWith(Ctx *T, Value self, Args *a) {
    Value p = argn(a, 0, NULL);
    (void)T;
    if (p.t != T_STR) return v_bool(0);
    return v_bool(AS_STR(p)->len <= SELFS->len && !memcmp(SELFS->data, AS_STR(p)->data, (size_t)AS_STR(p)->len));
}
static Value s_endsWith(Ctx *T, Value self, Args *a) {
    Value p = argn(a, 0, NULL);
    (void)T;
    if (p.t != T_STR) return v_bool(0);
    return v_bool(AS_STR(p)->len <= SELFS->len && !memcmp(SELFS->data + SELFS->len - AS_STR(p)->len, AS_STR(p)->data, (size_t)AS_STR(p)->len));
}
static Value s_contains(Ctx *T, Value self, Args *a) {
    Value p = argn(a, 0, NULL);
    if (p.t != T_STR) return rt_error_kind(T, "type", "contains() expects a string");
    return v_bool(find_sub(SELFS, AS_STR(p)->data, (size_t)AS_STR(p)->len, 0) >= 0);
}
static Value s_replace(Ctx *T, Value self, Args *a) {
    Value o = argn(a, 0, NULL), n = argn(a, 1, NULL);
    int64_t count = arg_int(T, a, 2, "count", -1), pos = 0, f, done = 0;
    SB sb;
    CHECK(T);
    if (o.t != T_STR) return rt_error_kind(T, "type", "replace() expects strings");
    n = to_str(T, n);
    if (AS_STR(o)->len == 0) return self;
    sb_init(&sb);
    while ((count < 0 || done < count) && (f = find_sub(SELFS, AS_STR(o)->data, (size_t)AS_STR(o)->len, pos)) >= 0) {
        sb_put(&sb, SELFS->data + pos, (size_t)(f - pos));
        sb_put(&sb, AS_STR(n)->data, (size_t)AS_STR(n)->len);
        pos = f + AS_STR(o)->len;
        done++;
    }
    sb_put(&sb, SELFS->data + pos, (size_t)(SELFS->len - pos));
    return str_from_sb(&sb);
}
static Value s_lines(Ctx *T, Value self, Args *a) {
    Value out = list_new(8);
    int64_t i = 0, s = 0, n = SELFS->len;
    (void)T; (void)a;
    while (i < n) {
        if (SELFS->data[i] == '\n' || SELFS->data[i] == '\r') {
            list_push(out, str_new(SELFS->data + s, (size_t)(i - s)));
            if (SELFS->data[i] == '\r' && i + 1 < n && SELFS->data[i + 1] == '\n') i++;
            s = i + 1;
        }
        i++;
    }
    if (s < n) list_push(out, str_new(SELFS->data + s, (size_t)(n - s)));
    return out;
}
static Value s_bytes(Ctx *T, Value self, Args *a) { Args b; Value v[1]; (void)a; b = *a; v[0] = self; b.argc = 1; b.argv = v; return bi_bytes(T, v_none(), &b); }
static Value s_chars(Ctx *T, Value self, Args *a) { (void)a; return iter_to_list(T, self); }
static Value s_toInt(Ctx *T, Value self, Args *a) {
    int64_t r;
    int base = (int)arg_int(T, a, 0, "base", 10);
    if (wk_parse_int(SELFS->data, &r, base) == 0) return v_int(r);
    return rt_error_kind(T, "value", "cannot convert \"%.60s\" to int (use int(s) to get none instead of an error)", SELFS->data);
}
static Value s_toFloat(Ctx *T, Value self, Args *a) {
    double d;
    (void)a;
    if (wk_parse_float(SELFS->data, &d) == 0) return v_float(d);
    return rt_error_kind(T, "value", "cannot convert \"%.60s\" to float (use float(s) to get none instead of an error)", SELFS->data);
}
static Value s_parseInt(Ctx *T, Value self, Args *a) { int64_t r; (void)T; if (wk_parse_int(SELFS->data, &r, (int)arg_int(T, a, 0, "base", 10)) == 0) return box_new(T_OK, v_int(r)); return box_new(T_ERR, str_fmt("invalid integer: \"%.60s\"", SELFS->data)); }
static Value s_parseFloat(Ctx *T, Value self, Args *a) { double d; (void)T; (void)a; if (wk_parse_float(SELFS->data, &d) == 0) return box_new(T_OK, v_float(d)); return box_new(T_ERR, str_fmt("invalid number: \"%.60s\"", SELFS->data)); }
static Value s_isEmpty(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_bool(SELFS->len == 0); }
static Value s_repeat(Ctx *T, Value self, Args *a) { return binop(T, TK_STAR, self, v_int(arg_int(T, a, 0, "n", 0))); }
static Value s_indexOf(Ctx *T, Value self, Args *a) {
    Value p = argn(a, 0, NULL);
    int64_t from = arg_int(T, a, 1, "start", 0), f;
    CHECK(T);
    if (p.t != T_STR) return rt_error_kind(T, "type", "indexOf() expects a string");
    if (from < 0) from = 0;
    {
        /* from is a code point index */
        int64_t b = 0, c = 0;
        while (b < SELFS->len && c < from) { b++; while (b < SELFS->len && ((unsigned char)SELFS->data[b] & 0xC0) == 0x80) b++; c++; }
        f = find_sub(SELFS, AS_STR(p)->data, (size_t)AS_STR(p)->len, b);
    }
    return v_int(f < 0 ? -1 : byte_to_cp(SELFS, f));
}
static Value s_lastIndexOf(Ctx *T, Value self, Args *a) {
    Value p = argn(a, 0, NULL);
    int64_t i;
    if (p.t != T_STR) return rt_error_kind(T, "type", "lastIndexOf() expects a string");
    for (i = SELFS->len - AS_STR(p)->len; i >= 0; i--)
        if (!memcmp(SELFS->data + i, AS_STR(p)->data, (size_t)AS_STR(p)->len)) return v_int(byte_to_cp(SELFS, i));
    return v_int(-1);
}
static Value s_count(Ctx *T, Value self, Args *a) {
    Value p = argn(a, 0, NULL);
    int64_t pos = 0, f, n = 0;
    if (p.t != T_STR) return rt_error_kind(T, "type", "count() expects a string");
    if (AS_STR(p)->len == 0) return v_int(str_cplen(SELFS) + 1);
    while ((f = find_sub(SELFS, AS_STR(p)->data, (size_t)AS_STR(p)->len, pos)) >= 0) { n++; pos = f + AS_STR(p)->len; }
    return v_int(n);
}
static Value s_slice(Ctx *T, Value self, Args *a) {
    int64_t n = str_cplen(SELFS);
    int64_t s = arg_int(T, a, 0, "start", 0), e = arg_present(a, 1, "end") && argn(a, 1, "end").t != T_NONE ? arg_int(T, a, 1, "end", n) : n;
    Value r = range_new(s, e, 1, 0);
    CHECK(T);
    if (s < 0) s += n;
    if (e < 0) e += n;
    AS_RANGE(r)->start = s < 0 ? 0 : s;
    AS_RANGE(r)->end = e;
    return index_get(T, self, r);
}
static Value s_substring(Ctx *T, Value self, Args *a) { return s_slice(T, self, a); }
static Value s_charAt(Ctx *T, Value self, Args *a) { return index_get(T, self, v_int(arg_int(T, a, 0, NULL, 0))); }
static Value s_format(Ctx *T, Value self, Args *a) {
    /* "{} {name} {0:.2f}".format(...) */
    SB sb;
    int64_t i = 0, n = SELFS->len;
    int auto_idx = 0;
    sb_init(&sb);
    while (i < n) {
        char c = SELFS->data[i];
        if (c == '{' && i + 1 < n && SELFS->data[i + 1] == '{') { sb_putc(&sb, '{'); i += 2; continue; }
        if (c == '}' && i + 1 < n && SELFS->data[i + 1] == '}') { sb_putc(&sb, '}'); i += 2; continue; }
        if (c == '{') {
            int64_t j = i + 1, colon = -1;
            Value v = v_none();
            while (j < n && SELFS->data[j] != '}') { if (SELFS->data[j] == ':' && colon < 0) colon = j; j++; }
            if (j >= n) { sb_free(&sb); return rt_error_kind(T, "value", "unmatched '{' in format string"); }
            {
                int64_t ke = colon >= 0 ? colon : j;
                char key[128];
                size_t kl = (size_t)(ke - i - 1);
                if (kl >= sizeof key) kl = sizeof key - 1;
                memcpy(key, SELFS->data + i + 1, kl);
                key[kl] = 0;
                if (kl == 0) v = argn(a, auto_idx++, NULL);
                else if (isdigit((unsigned char)key[0])) v = argn(a, atoi(key), NULL);
                else {
                    int k;
                    for (k = 0; k < a->nkw; k++) if (!strcmp(a->kwn[k]->name, key)) v = a->kwv[k];
                    if (a->argc == 1 && a->argv[0].t == T_MAP) map_get(NULL, a->argv[0], str_c(key), &v);
                }
                if (colon >= 0) { if (format_spec(T, v, SELFS->data + colon + 1, (size_t)(j - colon - 1), &sb) < 0) { sb_free(&sb); return NONEV; } }
                else value_str(T, v, &sb);
            }
            i = j + 1;
            continue;
        }
        sb_putc(&sb, c);
        i++;
    }
    return str_from_sb(&sb);
}
static Value pad_impl(Ctx *T, Value self, Args *a, int left) {
    int64_t w = arg_int(T, a, 0, "width", 0), cur = str_cplen(SELFS), k;
    const char *fill = arg_str(T, a, 1, "fill", " ");
    SB sb;
    CHECK(T);
    if (w <= cur || !*fill) return self;
    sb_init(&sb);
    if (!left) sb_put(&sb, SELFS->data, (size_t)SELFS->len);
    for (k = 0; k < w - cur; k++) sb_puts(&sb, fill);
    if (left) sb_put(&sb, SELFS->data, (size_t)SELFS->len);
    return str_from_sb(&sb);
}
static Value s_padStart(Ctx *T, Value self, Args *a) { return pad_impl(T, self, a, 1); }
static Value s_padEnd(Ctx *T, Value self, Args *a) { return pad_impl(T, self, a, 0); }
static Value s_center(Ctx *T, Value self, Args *a) {
    int64_t w = arg_int(T, a, 0, "width", 0), cur = str_cplen(SELFS), k, left, right;
    const char *fill = arg_str(T, a, 1, "fill", " ");
    SB sb;
    CHECK(T);
    if (w <= cur) return self;
    left = (w - cur) / 2;
    right = w - cur - left;
    sb_init(&sb);
    for (k = 0; k < left; k++) sb_puts(&sb, fill);
    sb_put(&sb, SELFS->data, (size_t)SELFS->len);
    for (k = 0; k < right; k++) sb_puts(&sb, fill);
    return str_from_sb(&sb);
}
static Value s_capitalize(Ctx *T, Value self, Args *a) {
    Value r = s_lower(T, self, a);
    if (AS_STR(r)->len) AS_STR(r)->data[0] = (char)toupper((unsigned char)AS_STR(r)->data[0]);
    return r;
}
static Value s_title(Ctx *T, Value self, Args *a) {
    Value r = s_lower(T, self, a);
    int64_t i;
    int start = 1;
    for (i = 0; i < AS_STR(r)->len; i++) {
        char c = AS_STR(r)->data[i];
        if (isalpha((unsigned char)c)) { if (start) AS_STR(r)->data[i] = (char)toupper((unsigned char)c); start = 0; }
        else start = 1;
    }
    return r;
}
#define SPRED(name, test) static Value name(Ctx *T, Value self, Args *a) { int64_t i; (void)T; (void)a; if (!SELFS->len) return v_bool(0); for (i = 0; i < SELFS->len; i++) { unsigned char c = (unsigned char)SELFS->data[i]; if (!(test)) return v_bool(0); } return v_bool(1); }
SPRED(s_isDigit, isdigit(c))
SPRED(s_isAlpha, isalpha(c) || c >= 0x80)
SPRED(s_isAlnum, isalnum(c) || c >= 0x80)
SPRED(s_isSpace, is_ws((char)c))
SPRED(s_isUpper, !islower(c))
SPRED(s_isLower, !isupper(c))
static Value s_reverse(Ctx *T, Value self, Args *a) { Args b; Value v[1]; (void)a; memset(&b, 0, sizeof b); v[0] = self; b.argc = 1; b.argv = v; return bi_reversed(T, v_none(), &b); }
static Value s_join(Ctx *T, Value self, Args *a) {
    Value l = want_list(T, argn(a, 0, NULL), "join()");
    SB sb;
    int64_t i;
    CHECK(T);
    sb_init(&sb);
    for (i = 0; i < AS_LIST(l)->len; i++) {
        if (i) sb_put(&sb, SELFS->data, (size_t)SELFS->len);
        value_str(T, AS_LIST(l)->items[i], &sb);
    }
    return str_from_sb(&sb);
}
static Value s_removePrefix(Ctx *T, Value self, Args *a) {
    Value p = argn(a, 0, NULL);
    if (s_startsWith(T, self, a).u.i) return str_new(SELFS->data + AS_STR(p)->len, (size_t)(SELFS->len - AS_STR(p)->len));
    return self;
}
static Value s_removeSuffix(Ctx *T, Value self, Args *a) {
    Value p = argn(a, 0, NULL);
    if (s_endsWith(T, self, a).u.i) return str_new(SELFS->data, (size_t)(SELFS->len - AS_STR(p)->len));
    return self;
}
static Value s_ord(Ctx *T, Value self, Args *a) { Args b; Value v[1]; (void)a; memset(&b, 0, sizeof b); v[0] = self; b.argc = 1; b.argv = v; return bi_ord(T, v_none(), &b); }
static Value s_toStr(Ctx *T, Value self, Args *a) { (void)T; (void)a; return self; }
extern Value bytes_new(Value str);
static Value s_encode(Ctx *T, Value self, Args *a) { (void)T; (void)a; return bytes_new(self); }
static Value s_equalsIgnoreCase(Ctx *T, Value self, Args *a) {
    Value o = argn(a, 0, NULL);
    int64_t i;
    (void)T;
    if (o.t != T_STR || AS_STR(o)->len != SELFS->len) return v_bool(0);
    for (i = 0; i < SELFS->len; i++) if (tolower((unsigned char)SELFS->data[i]) != tolower((unsigned char)AS_STR(o)->data[i])) return v_bool(0);
    return v_bool(1);
}

/* ═══════════════════════════ list methods ═════════════════════════════ */
#define SELFL (AS_LIST(self))
static Value l_len(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_int(SELFL->len); }
static Value l_push(Ctx *T, Value self, Args *a) {
    int i;
    (void)T;
    for (i = 0; i < a->argc; i++) list_push(self, a->argv[i]);
    return NONEV;
}
static Value l_pop(Ctx *T, Value self, Args *a) {
    int64_t i;
    Value v;
    if (SELFL->len == 0) return NONEV;
    if (a->argc == 0) return SELFL->items[--SELFL->len];
    i = arg_int(T, a, 0, NULL, -1);
    CHECK(T);
    if (i < 0) i += SELFL->len;
    if (i < 0 || i >= SELFL->len) return rt_error_kind(T, "index", "pop index out of range");
    v = SELFL->items[i];
    memmove(SELFL->items + i, SELFL->items + i + 1, sizeof(Value) * (size_t)(SELFL->len - i - 1));
    SELFL->len--;
    return v;
}
static Value l_shift(Ctx *T, Value self, Args *a) {
    Value v;
    (void)T; (void)a;
    if (SELFL->len == 0) return NONEV;
    v = SELFL->items[0];
    memmove(SELFL->items, SELFL->items + 1, sizeof(Value) * (size_t)(SELFL->len - 1));
    SELFL->len--;
    return v;
}
static Value l_unshift(Ctx *T, Value self, Args *a) {
    Value v = argn(a, 0, NULL);
    (void)T;
    list_push(self, v);
    memmove(SELFL->items + 1, SELFL->items, sizeof(Value) * (size_t)(SELFL->len - 1));
    SELFL->items[0] = v;
    return NONEV;
}
static Value l_extend(Ctx *T, Value self, Args *a) {
    Value o = iter_to_list(T, argn(a, 0, NULL));
    int64_t i, n;
    CHECK(T);
    n = AS_LIST(o)->len;
    for (i = 0; i < n; i++) list_push(self, AS_LIST(o)->items[i]);
    return NONEV;
}
static Value l_insert(Ctx *T, Value self, Args *a) {
    int64_t i = arg_int(T, a, 0, "index", 0);
    Value v = argn(a, 1, "value");
    CHECK(T);
    if (i < 0) i += SELFL->len;
    if (i < 0) i = 0;
    if (i > SELFL->len) i = SELFL->len;
    list_push(self, v);
    memmove(SELFL->items + i + 1, SELFL->items + i, sizeof(Value) * (size_t)(SELFL->len - 1 - i));
    SELFL->items[i] = v;
    return NONEV;
}
static Value l_remove(Ctx *T, Value self, Args *a) {
    Value v = argn(a, 0, NULL);
    int64_t i;
    for (i = 0; i < SELFL->len; i++) {
        if (value_equal(SELFL->items[i], v)) {
            memmove(SELFL->items + i, SELFL->items + i + 1, sizeof(Value) * (size_t)(SELFL->len - i - 1));
            SELFL->len--;
            return v_bool(1);
        }
    }
    (void)T;
    return v_bool(0);
}
static Value l_removeAt(Ctx *T, Value self, Args *a) { return l_pop(T, self, a); }
static Value l_clear(Ctx *T, Value self, Args *a) { (void)T; (void)a; SELFL->len = 0; return NONEV; }
static Value l_reverse(Ctx *T, Value self, Args *a) {
    int64_t i, j;
    (void)T; (void)a;
    for (i = 0, j = SELFL->len - 1; i < j; i++, j--) { Value t = SELFL->items[i]; SELFL->items[i] = SELFL->items[j]; SELFL->items[j] = t; }
    return NONEV;
}
static Value l_sort(Ctx *T, Value self, Args *a) {
    Value key = kwarg(a, "key"), cmp = kwarg(a, "cmp");
    if (a->argc > 0 && key.t == T_NONE) key = a->argv[0];
    sort_values(T, self, key, cmp, truthy(kwarg(a, "reverse")), 1);
    return NONEV;
}
static Value l_sorted(Ctx *T, Value self, Args *a) {
    Value key = kwarg(a, "key"), cmp = kwarg(a, "cmp");
    if (a->argc > 0 && key.t == T_NONE) key = a->argv[0];
    return sort_values(T, self, key, cmp, truthy(kwarg(a, "reverse")), 0);
}
static Value l_sortBy(Ctx *T, Value self, Args *a) { return sort_values(T, self, argn(a, 0, "key"), v_none(), truthy(kwarg(a, "reverse")), 0); }
static Value l_contains(Ctx *T, Value self, Args *a) {
    int64_t i;
    Value v = argn(a, 0, NULL);
    (void)T;
    for (i = 0; i < SELFL->len; i++) if (value_equal(SELFL->items[i], v)) return v_bool(1);
    return v_bool(0);
}
static Value l_indexOf(Ctx *T, Value self, Args *a) {
    int64_t i;
    Value v = argn(a, 0, NULL);
    (void)T;
    for (i = 0; i < SELFL->len; i++) if (value_equal(SELFL->items[i], v)) return v_int(i);
    return v_int(-1);
}
static Value l_isEmpty(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_bool(SELFL->len == 0); }
static Value l_first(Ctx *T, Value self, Args *a) {
    (void)T;
    if (a->argc > 0) { int64_t n = num_i(a->argv[0]), i; Value o = list_new(n); for (i = 0; i < n && i < SELFL->len; i++) list_push(o, SELFL->items[i]); return o; }
    return SELFL->len ? SELFL->items[0] : NONEV;
}
static Value l_last(Ctx *T, Value self, Args *a) {
    (void)T;
    if (a->argc > 0) { int64_t n = num_i(a->argv[0]), i, s = SELFL->len - n; Value o = list_new(n); if (s < 0) s = 0; for (i = s; i < SELFL->len; i++) list_push(o, SELFL->items[i]); return o; }
    return SELFL->len ? SELFL->items[SELFL->len - 1] : NONEV;
}
static Value l_get(Ctx *T, Value self, Args *a) {
    int64_t i = arg_int(T, a, 0, NULL, 0);
    CHECK(T);
    if (i < 0) i += SELFL->len;
    if (i < 0 || i >= SELFL->len) return arg_present(a, 1, "default") ? argn(a, 1, "default") : NONEV;
    return SELFL->items[i];
}
static Value l_slice(Ctx *T, Value self, Args *a) {
    int64_t n = SELFL->len;
    int64_t s = arg_int(T, a, 0, "start", 0);
    Value ev = argn(a, 1, "end");
    int64_t e = ev.t == T_NONE ? n : arg_int(T, a, 1, "end", n), i;
    Value o;
    CHECK(T);
    if (s < 0) s += n;
    if (e < 0) e += n;
    if (s < 0) s = 0;
    if (e > n) e = n;
    o = list_new(e > s ? e - s : 0);
    for (i = s; i < e; i++) list_push(o, SELFL->items[i]);
    return o;
}
static Value l_join(Ctx *T, Value self, Args *a) {
    const char *sep = arg_str(T, a, 0, "sep", "");
    SB sb;
    int64_t i;
    size_t sl = strlen(sep);
    sb_init(&sb);
    for (i = 0; i < SELFL->len; i++) {
        if (i) sb_put(&sb, sep, sl);
        value_str(T, SELFL->items[i], &sb);
    }
    return str_from_sb(&sb);
}
static Value l_map(Ctx *T, Value self, Args *a) { return list_map_fn(T, self, argn(a, 0, "fn")); }
static Value l_filter(Ctx *T, Value self, Args *a) { return list_filter_fn(T, self, argn(a, 0, "fn")); }
static Value l_reject(Ctx *T, Value self, Args *a) {
    int64_t k;
    Value out = list_new(4), fn = argn(a, 0, "fn");
    for (k = 0; k < SELFL->len; k++) { Value x = SELFL->items[k], r = call1(T, fn, x); CHECK(T); if (!truthy(r)) list_push(out, x); }
    return out;
}
static Value l_reduce(Ctx *T, Value self, Args *a) { return list_reduce_fn(T, self, argn(a, 0, "fn"), argn(a, 1, "init"), arg_present(a, 1, "init")); }
static Value l_forEach(Ctx *T, Value self, Args *a) {
    int64_t k;
    Value fn = argn(a, 0, "fn");
    int two = fn.t == T_FUNC && AS_FUNC(fn)->decl->l1.n == 2;
    for (k = 0; k < SELFL->len; k++) {
        if (two) call2(T, fn, SELFL->items[k], v_int(k)); else call1(T, fn, SELFL->items[k]);
        CHECK(T);
    }
    return NONEV;
}
static Value l_any(Ctx *T, Value self, Args *a) { Args b; Value v[2]; memset(&b, 0, sizeof b); v[0] = self; v[1] = argn(a, 0, "fn"); b.argc = 2; b.argv = v; return any_all(T, &b, 0); }
static Value l_all(Ctx *T, Value self, Args *a) { Args b; Value v[2]; memset(&b, 0, sizeof b); v[0] = self; v[1] = argn(a, 0, "fn"); b.argc = 2; b.argv = v; return any_all(T, &b, 1); }
static Value l_sum(Ctx *T, Value self, Args *a) { (void)a; return sum_list(T, self); }
static Value l_min(Ctx *T, Value self, Args *a) { Args b = *a; Value v[1]; v[0] = self; b.argc = 1; b.argv = v; return minmax(T, &b, 0); }
static Value l_max(Ctx *T, Value self, Args *a) { Args b = *a; Value v[1]; v[0] = self; b.argc = 1; b.argv = v; return minmax(T, &b, 1); }
static Value l_avg(Ctx *T, Value self, Args *a) {
    Value s;
    (void)a;
    if (!SELFL->len) return rt_error_kind(T, "value", "average of an empty list");
    s = sum_list(T, self);
    CHECK(T);
    return v_float(num_f(s) / (double)SELFL->len);
}
static Value l_count(Ctx *T, Value self, Args *a) {
    int64_t i, n = 0;
    Value v = argn(a, 0, NULL);
    if (v.t == T_FUNC || v.t == T_BUILTIN || v.t == T_BOUND) {
        for (i = 0; i < SELFL->len; i++) { Value r = call1(T, v, SELFL->items[i]); CHECK(T); if (truthy(r)) n++; }
        return v_int(n);
    }
    if (a->argc == 0) return v_int(SELFL->len);
    for (i = 0; i < SELFL->len; i++) if (value_equal(SELFL->items[i], v)) n++;
    return v_int(n);
}
static void flat_into(Value out, Value l, int depth) {
    int64_t i;
    for (i = 0; i < AS_LIST(l)->len; i++) {
        Value x = AS_LIST(l)->items[i];
        if ((x.t == T_LIST) && depth > 0) flat_into(out, x, depth - 1);
        else if (x.t == T_TUPLE && depth > 0) { int64_t k; for (k = 0; k < AS_TUPLE(x)->len; k++) list_push(out, AS_TUPLE(x)->items[k]); }
        else list_push(out, x);
    }
}
static Value l_flat(Ctx *T, Value self, Args *a) { Value out = list_new(SELFL->len); flat_into(out, self, (int)arg_int(T, a, 0, "depth", 1)); return out; }
static Value l_flatMap(Ctx *T, Value self, Args *a) { Value m = list_map_fn(T, self, argn(a, 0, "fn")), out; CHECK(T); out = list_new(AS_LIST(m)->len); flat_into(out, m, 1); return out; }
static Value l_zip(Ctx *T, Value self, Args *a) { Args b; Value v[16]; int i; memset(&b, 0, sizeof b); v[0] = self; for (i = 0; i < a->argc && i < 15; i++) v[i + 1] = a->argv[i]; b.argc = i + 1; b.argv = v; return bi_zip(T, v_none(), &b); }
static Value l_enumerate(Ctx *T, Value self, Args *a) { Args b = *a; Value v[2]; v[0] = self; v[1] = argn(a, 0, "start"); b.argc = a->argc ? 2 : 1; b.argv = v; return bi_enumerate(T, v_none(), &b); }
static Value l_unique(Ctx *T, Value self, Args *a) {
    Value out = list_new(SELFL->len), seen = map_new();
    int64_t i;
    (void)a;
    for (i = 0; i < SELFL->len; i++) {
        Value x = SELFL->items[i];
        int ok;
        value_hash(x, &ok);
        if (ok) {
            if (map_get(NULL, seen, x, NULL)) continue;
            map_set(T, seen, x, v_bool(1));
            list_push(out, x);
        } else {
            int64_t k, dup = 0;
            for (k = 0; k < AS_LIST(out)->len; k++) if (value_equal(AS_LIST(out)->items[k], x)) { dup = 1; break; }
            if (!dup) list_push(out, x);
        }
    }
    return out;
}
static Value l_find(Ctx *T, Value self, Args *a) {
    int64_t i;
    Value fn = argn(a, 0, "fn");
    for (i = 0; i < SELFL->len; i++) { Value r = call1(T, fn, SELFL->items[i]); CHECK(T); if (truthy(r)) return SELFL->items[i]; }
    return NONEV;
}
static Value l_findIndex(Ctx *T, Value self, Args *a) {
    int64_t i;
    Value fn = argn(a, 0, "fn");
    for (i = 0; i < SELFL->len; i++) { Value r = call1(T, fn, SELFL->items[i]); CHECK(T); if (truthy(r)) return v_int(i); }
    return v_int(-1);
}
static Value l_take(Ctx *T, Value self, Args *a) { Args b; Value v[2]; memset(&b, 0, sizeof b); v[0] = v_int(0); v[1] = v_int(arg_int(T, a, 0, "n", 0)); b.argc = 2; b.argv = v; return l_slice(T, self, &b); }
static Value l_skip(Ctx *T, Value self, Args *a) { Args b; Value v[1]; memset(&b, 0, sizeof b); v[0] = v_int(arg_int(T, a, 0, "n", 0)); b.argc = 1; b.argv = v; return l_slice(T, self, &b); }
static Value l_chunk(Ctx *T, Value self, Args *a) {
    int64_t n = arg_int(T, a, 0, "size", 1), i;
    Value out = list_new(4), cur = v_none();
    CHECK(T);
    if (n <= 0) return rt_error_kind(T, "value", "chunk size must be positive");
    for (i = 0; i < SELFL->len; i++) {
        if (i % n == 0) { cur = list_new(n); list_push(out, cur); }
        list_push(cur, SELFL->items[i]);
    }
    return out;
}
static Value l_groupBy(Ctx *T, Value self, Args *a) {
    Value out = map_new(), fn = argn(a, 0, "key");
    int64_t i;
    for (i = 0; i < SELFL->len; i++) {
        Value k = call1(T, fn, SELFL->items[i]), g;
        CHECK(T);
        if (!map_get(T, out, k, &g)) { CHECK(T); g = list_new(4); if (map_set(T, out, k, g) < 0) return NONEV; }
        list_push(g, SELFL->items[i]);
    }
    return out;
}
static Value l_copy(Ctx *T, Value self, Args *a) { (void)T; (void)a; return list_from(SELFL->items, SELFL->len); }
static Value l_toList(Ctx *T, Value self, Args *a) { (void)T; (void)a; return self.t == T_LIST ? self : iter_to_list(T, self); }
static Value l_reversed(Ctx *T, Value self, Args *a) { Args b; Value v[1]; (void)a; memset(&b, 0, sizeof b); v[0] = self; b.argc = 1; b.argv = v; return bi_reversed(T, v_none(), &b); }
static Value l_fill(Ctx *T, Value self, Args *a) { int64_t i; Value v = argn(a, 0, NULL); (void)T; for (i = 0; i < SELFL->len; i++) SELFL->items[i] = v; return self; }

/* ═══════════════════════════ map methods ══════════════════════════════ */
static Value m_get(Ctx *T, Value self, Args *a) {
    Value out;
    if (map_get(T, self, argn(a, 0, "key"), &out)) return out;
    CHECK(T);
    return argn(a, 1, "default");
}
static Value m_set(Ctx *T, Value self, Args *a) { map_set(T, self, argn(a, 0, "key"), argn(a, 1, "value")); return NONEV; }
static Value m_has(Ctx *T, Value self, Args *a) { int r = map_get(T, self, argn(a, 0, "key"), NULL); CHECK(T); return v_bool(r); }
static Value m_delete(Ctx *T, Value self, Args *a) { Value out = v_none(); map_del(T, self, argn(a, 0, "key"), &out); return out; }
static Value m_keys(Ctx *T, Value self, Args *a) { Value o = list_new(AS_MAP(self)->len), k; int64_t p = 0; (void)T; (void)a; while (map_iter(self, &p, &k, NULL)) list_push(o, k); return o; }
static Value m_values(Ctx *T, Value self, Args *a) { Value o = list_new(AS_MAP(self)->len), v; int64_t p = 0; (void)T; (void)a; while (map_iter(self, &p, NULL, &v)) list_push(o, v); return o; }
static Value m_entries(Ctx *T, Value self, Args *a) {
    Value o = list_new(AS_MAP(self)->len), k, v;
    int64_t p = 0;
    (void)T; (void)a;
    while (map_iter(self, &p, &k, &v)) { Value e = list_new(2); list_push(e, k); list_push(e, v); list_push(o, e); }
    return o;
}
static Value m_len(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_int(AS_MAP(self)->len); }
static Value m_isEmpty(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_bool(AS_MAP(self)->len == 0); }
static Value m_clear(Ctx *T, Value self, Args *a) { Map *m = AS_MAP(self); (void)T; (void)a; m->len = m->used = m->cap = m->icap = 0; m->ents = NULL; m->idx = NULL; return NONEV; }
static Value m_merge(Ctx *T, Value self, Args *a) { return binop(T, TK_PLUS, self, argn(a, 0, NULL)); }
static Value m_update(Ctx *T, Value self, Args *a) {
    Value o = argn(a, 0, NULL), k, v;
    int64_t p = 0;
    if (o.t != T_MAP) return rt_error_kind(T, "type", "update() expects a map");
    while (map_iter(o, &p, &k, &v)) map_set(T, self, k, v);
    return NONEV;
}
static Value m_forEach(Ctx *T, Value self, Args *a) {
    Value fn = argn(a, 0, "fn"), snap = m_entries(T, self, a);
    int64_t i;
    for (i = 0; i < AS_LIST(snap)->len; i++) {
        Value e = AS_LIST(snap)->items[i];
        call2(T, fn, AS_LIST(e)->items[0], AS_LIST(e)->items[1]);
        CHECK(T);
    }
    return NONEV;
}
static Value m_filter(Ctx *T, Value self, Args *a) {
    Value fn = argn(a, 0, "fn"), out = map_new(), k, v;
    int64_t p = 0;
    while (map_iter(self, &p, &k, &v)) { Value r = call2(T, fn, k, v); CHECK(T); if (truthy(r)) map_set(T, out, k, v); }
    return out;
}
static Value m_mapValues(Ctx *T, Value self, Args *a) {
    Value fn = argn(a, 0, "fn"), out = map_new(), k, v;
    int64_t p = 0;
    while (map_iter(self, &p, &k, &v)) { Value r = call1(T, fn, v); CHECK(T); map_set(T, out, k, r); }
    return out;
}
static Value m_copy(Ctx *T, Value self, Args *a) { Value out = map_new(), k, v; int64_t p = 0; (void)a; while (map_iter(self, &p, &k, &v)) map_set(T, out, k, v); return out; }
static Value m_setDefault(Ctx *T, Value self, Args *a) {
    Value out;
    if (map_get(T, self, argn(a, 0, "key"), &out)) return out;
    CHECK(T);
    map_set(T, self, argn(a, 0, "key"), argn(a, 1, "default"));
    return argn(a, 1, "default");
}

/* ═══════════════════════════ option / result methods ══════════════════ */
static Value o_inner(Value self) { return (self.t == T_SOME || self.t == T_OK || self.t == T_ERR) ? AS_BOX(self)->v : v_none(); }
static Value o_isSome(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_bool(self.t == T_SOME); }
static Value o_isNone(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_bool(self.t == T_NONE); }
static Value o_isOk(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_bool(self.t == T_OK); }
static Value o_isErr(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_bool(self.t == T_ERR); }
static Value o_unwrap(Ctx *T, Value self, Args *a) {
    (void)a;
    if (self.t == T_SOME || self.t == T_OK) return AS_BOX(self)->v;
    if (self.t == T_ERR) { SB sb; Value m; sb_init(&sb); sb_puts(&sb, "called unwrap() on err("); value_str(T, AS_BOX(self)->v, &sb); sb_putc(&sb, ')'); m = str_from_sb(&sb); return rt_panic(T, "%s", AS_STR(m)->data); }
    if (self.t == T_NONE) return rt_panic(T, "called unwrap() on none");
    return self;
}
static Value o_expect(Ctx *T, Value self, Args *a) {
    if (self.t == T_SOME || self.t == T_OK) return AS_BOX(self)->v;
    if (self.t == T_NONE || self.t == T_ERR) {
        SB sb;
        Value m;
        sb_init(&sb);
        value_str(T, argn(a, 0, "msg"), &sb);
        if (self.t == T_ERR) { sb_puts(&sb, ": "); value_str(T, AS_BOX(self)->v, &sb); }
        m = str_from_sb(&sb);
        return rt_panic(T, "%s", AS_STR(m)->data);
    }
    return self;
}
static Value o_unwrapOr(Ctx *T, Value self, Args *a) { (void)T; return (self.t == T_SOME || self.t == T_OK) ? AS_BOX(self)->v : argn(a, 0, "default"); }
static Value o_unwrapOrElse(Ctx *T, Value self, Args *a) {
    if (self.t == T_SOME || self.t == T_OK) return AS_BOX(self)->v;
    if (self.t == T_ERR) return call1(T, argn(a, 0, "fn"), AS_BOX(self)->v);
    return call0(T, argn(a, 0, "fn"));
}
static Value o_unwrapErr(Ctx *T, Value self, Args *a) { (void)a; if (self.t == T_ERR) return AS_BOX(self)->v; return rt_panic(T, "called unwrapErr() on a non-err value"); }
static Value o_map(Ctx *T, Value self, Args *a) {
    Value r;
    if (self.t == T_SOME || self.t == T_OK) { r = call1(T, argn(a, 0, "fn"), AS_BOX(self)->v); CHECK(T); return box_new(self.t, r); }
    return self;
}
static Value o_mapErr(Ctx *T, Value self, Args *a) {
    Value r;
    if (self.t == T_ERR) { r = call1(T, argn(a, 0, "fn"), AS_BOX(self)->v); CHECK(T); return box_new(T_ERR, r); }
    return self;
}
static Value o_andThen(Ctx *T, Value self, Args *a) {
    if (self.t == T_SOME || self.t == T_OK) return call1(T, argn(a, 0, "fn"), AS_BOX(self)->v);
    return self;
}
static Value o_orElse(Ctx *T, Value self, Args *a) {
    if (self.t == T_NONE) return call0(T, argn(a, 0, "fn"));
    if (self.t == T_ERR) return call1(T, argn(a, 0, "fn"), AS_BOX(self)->v);
    return self;
}
static Value o_ok(Ctx *T, Value self, Args *a) { (void)T; (void)a; return self.t == T_OK ? box_new(T_SOME, AS_BOX(self)->v) : v_none(); }
static Value o_err(Ctx *T, Value self, Args *a) { (void)T; (void)a; return self.t == T_ERR ? box_new(T_SOME, AS_BOX(self)->v) : v_none(); }
static Value o_value(Ctx *T, Value self, Args *a) { (void)T; (void)a; return o_inner(self); }

/* ═══════════════════════════ number methods ═══════════════════════════ */
static Value n_abs(Ctx *T, Value self, Args *a) { Args b; Value v[1]; (void)a; memset(&b, 0, sizeof b); v[0] = self; b.argc = 1; b.argv = v; return bi_abs(T, v_none(), &b); }
static Value n_round(Ctx *T, Value self, Args *a) { Args b = *a; Value v[2]; v[0] = self; v[1] = argn(a, 0, "digits"); b.argc = a->argc ? 2 : 1; b.argv = v; return bi_round(T, v_none(), &b); }
static Value n_floor(Ctx *T, Value self, Args *a) { (void)T; (void)a; return self.t == T_FLOAT ? v_int((int64_t)floor(self.u.f)) : self; }
static Value n_ceil(Ctx *T, Value self, Args *a) { (void)T; (void)a; return self.t == T_FLOAT ? v_int((int64_t)ceil(self.u.f)) : self; }
static Value n_sqrt(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_float(sqrt(num_f(self))); }
static Value n_toStr(Ctx *T, Value self, Args *a) { (void)a; return to_str(T, self); }
static Value n_toFixed(Ctx *T, Value self, Args *a) { char buf[64]; snprintf(buf, sizeof buf, "%.*f", (int)arg_int(T, a, 0, "digits", 0), num_f(self)); return str_c(buf); }
static Value n_toInt(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_int(num_i(self)); }
static Value n_toFloat(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_float(num_f(self)); }
static Value n_clamp(Ctx *T, Value self, Args *a) {
    Value lo = argn(a, 0, "lo"), hi = argn(a, 1, "hi");
    int ok;
    if (value_compare(T, self, lo, &ok) < 0) return lo;
    if (value_compare(T, self, hi, &ok) > 0) return hi;
    return self;
}
static Value n_isNan(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_bool(self.t == T_FLOAT && self.u.f != self.u.f); }
static Value n_pow(Ctx *T, Value self, Args *a) { return binop(T, TK_STARSTAR, self, argn(a, 0, NULL)); }
static Value n_times(Ctx *T, Value self, Args *a) {
    int64_t i, n = num_i(self);
    Value fn = argn(a, 0, "fn"), out = list_new(n > 0 ? n : 0);
    for (i = 0; i < n; i++) { Value r = call1(T, fn, v_int(i)); CHECK(T); list_push(out, r); }
    return out;
}

/* ═══════════════════════════ channel / range methods ══════════════════ */
static Value c_send(Ctx *T, Value self, Args *a) { chan_send(T, AS_CHAN(self), argn(a, 0, NULL)); return NONEV; }
static Value c_recv(Ctx *T, Value self, Args *a) { Value out; if (!chan_recv(T, AS_CHAN(self), arg_float(T, a, 0, "timeout", -1), &out)) return NONEV; return out; }
static Value c_tryRecv(Ctx *T, Value self, Args *a) { Value out; (void)a; if (!chan_recv(T, AS_CHAN(self), 0, &out)) return NONEV; return box_new(T_SOME, out); }
static Value c_close(Ctx *T, Value self, Args *a) {
    Chan *c = AS_CHAN(self);
    (void)T; (void)a;
    plat_mutex_lock(&c->m);
    c->closed = 1;
    plat_cond_broadcast(&c->c);
    plat_mutex_unlock(&c->m);
    return NONEV;
}
static Value c_len(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_int(AS_CHAN(self)->count); }
static Value c_isClosed(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_bool(AS_CHAN(self)->closed); }
static Value r_contains(Ctx *T, Value self, Args *a) { Value l = list_new(1); (void)l; return binop(T, TK_EQEQ, v_bool(1), v_bool(1)).u.i ? (Value){T_BOOL, 0, {0}} : NONEV; (void)self; (void)a; }
static Value r_len(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_int(range_len(AS_RANGE(self))); }
static Value r_step(Ctx *T, Value self, Args *a) {
    Range *r = AS_RANGE(self);
    int64_t st = arg_int(T, a, 0, "n", 1);
    CHECK(T);
    if (st == 0) return rt_error_kind(T, "value", "step must not be zero");
    return range_new(r->start, r->end, st, r->inclusive);
}

/* ═══════════════════════════ method tables ════════════════════════════ */
typedef struct MEnt { const char *name; BuiltinFn fn; int prop; Sym *sym; } MEnt;

static MEnt STR_M[] = {
    {"len", s_len, 1}, {"length", s_len, 1}, {"byteLen", s_byteLen, 0}, {"upper", s_upper, 0}, {"toUpper", s_upper, 0},
    {"toUpperCase", s_upper, 0}, {"lower", s_lower, 0}, {"toLower", s_lower, 0}, {"toLowerCase", s_lower, 0},
    {"trim", s_trim, 0}, {"strip", s_trim, 0}, {"trimStart", s_trimStart, 0}, {"trimLeft", s_trimStart, 0},
    {"lstrip", s_trimStart, 0}, {"trimEnd", s_trimEnd, 0}, {"trimRight", s_trimEnd, 0}, {"rstrip", s_trimEnd, 0},
    {"split", s_split, 0}, {"startsWith", s_startsWith, 0}, {"endsWith", s_endsWith, 0}, {"contains", s_contains, 0},
    {"includes", s_contains, 0}, {"replace", s_replace, 0}, {"replaceAll", s_replace, 0}, {"lines", s_lines, 0},
    {"bytes", s_bytes, 0}, {"chars", s_chars, 0}, {"toInt", s_toInt, 0}, {"toFloat", s_toFloat, 0},
    {"parseInt", s_parseInt, 0}, {"parseFloat", s_parseFloat, 0}, {"isEmpty", s_isEmpty, 0}, {"repeat", s_repeat, 0},
    {"indexOf", s_indexOf, 0}, {"find", s_indexOf, 0}, {"lastIndexOf", s_lastIndexOf, 0}, {"count", s_count, 0},
    {"slice", s_slice, 0}, {"substring", s_substring, 0}, {"substr", s_substring, 0}, {"charAt", s_charAt, 0},
    {"format", s_format, 0}, {"padStart", s_padStart, 0}, {"padLeft", s_padStart, 0}, {"padEnd", s_padEnd, 0},
    {"padRight", s_padEnd, 0}, {"center", s_center, 0}, {"capitalize", s_capitalize, 0}, {"title", s_title, 0},
    {"isDigit", s_isDigit, 0}, {"isNumeric", s_isDigit, 0}, {"isAlpha", s_isAlpha, 0}, {"isAlnum", s_isAlnum, 0},
    {"isSpace", s_isSpace, 0}, {"isUpper", s_isUpper, 0}, {"isLower", s_isLower, 0}, {"reverse", s_reverse, 0},
    {"reversed", s_reverse, 0}, {"join", s_join, 0}, {"removePrefix", s_removePrefix, 0},
    {"removeSuffix", s_removeSuffix, 0}, {"ord", s_ord, 0}, {"toString", s_toStr, 0}, {"toStr", s_toStr, 0},
    {"equalsIgnoreCase", s_equalsIgnoreCase, 0}, {"words", s_split, 0}, {"encode", s_encode, 0}, {NULL, NULL, 0}
};
static MEnt LIST_M[] = {
    {"len", l_len, 1}, {"length", l_len, 1}, {"size", l_len, 1}, {"push", l_push, 0}, {"append", l_push, 0}, {"add", l_push, 0},
    {"pop", l_pop, 0}, {"shift", l_shift, 0}, {"unshift", l_unshift, 0}, {"extend", l_extend, 0}, {"insert", l_insert, 0},
    {"remove", l_remove, 0}, {"removeAt", l_removeAt, 0}, {"clear", l_clear, 0}, {"reverse", l_reverse, 0},
    {"sort", l_sort, 0}, {"sorted", l_sorted, 0}, {"sortBy", l_sortBy, 0}, {"contains", l_contains, 0},
    {"includes", l_contains, 0}, {"indexOf", l_indexOf, 0}, {"isEmpty", l_isEmpty, 0}, {"first", l_first, 0},
    {"last", l_last, 0}, {"get", l_get, 0}, {"slice", l_slice, 0}, {"join", l_join, 0}, {"map", l_map, 0},
    {"filter", l_filter, 0}, {"reject", l_reject, 0}, {"reduce", l_reduce, 0}, {"fold", l_reduce, 0}, {"forEach", l_forEach, 0},
    {"each", l_forEach, 0}, {"any", l_any, 0}, {"some", l_any, 0}, {"all", l_all, 0}, {"every", l_all, 0},
    {"sum", l_sum, 0}, {"min", l_min, 0}, {"max", l_max, 0}, {"avg", l_avg, 0}, {"mean", l_avg, 0},
    {"count", l_count, 0}, {"flat", l_flat, 0}, {"flatten", l_flat, 0}, {"flatMap", l_flatMap, 0}, {"zip", l_zip, 0},
    {"enumerate", l_enumerate, 0}, {"unique", l_unique, 0}, {"dedup", l_unique, 0}, {"find", l_find, 0},
    {"findIndex", l_findIndex, 0}, {"take", l_take, 0}, {"skip", l_skip, 0}, {"drop", l_skip, 0}, {"chunk", l_chunk, 0},
    {"chunks", l_chunk, 0}, {"groupBy", l_groupBy, 0}, {"copy", l_copy, 0}, {"clone", l_copy, 0}, {"toList", l_toList, 0},
    {"reversed", l_reversed, 0}, {"fill", l_fill, 0}, {NULL, NULL, 0}
};
static MEnt MAP_M[] = {
    {"get", m_get, 0}, {"set", m_set, 0}, {"put", m_set, 0}, {"insert", m_set, 0}, {"has", m_has, 0},
    {"contains", m_has, 0}, {"containsKey", m_has, 0}, {"hasKey", m_has, 0}, {"delete", m_delete, 0}, {"remove", m_delete, 0},
    {"pop", m_delete, 0}, {"keys", m_keys, 0}, {"values", m_values, 0}, {"entries", m_entries, 0}, {"items", m_entries, 0},
    {"len", m_len, 1}, {"length", m_len, 1}, {"size", m_len, 1}, {"isEmpty", m_isEmpty, 0}, {"clear", m_clear, 0},
    {"merge", m_merge, 0}, {"update", m_update, 0}, {"forEach", m_forEach, 0}, {"filter", m_filter, 0},
    {"mapValues", m_mapValues, 0}, {"copy", m_copy, 0}, {"clone", m_copy, 0}, {"setDefault", m_setDefault, 0},
    {"getOrInsert", m_setDefault, 0}, {NULL, NULL, 0}
};
static MEnt OPT_M[] = {
    {"isSome", o_isSome, 0}, {"isNone", o_isNone, 0}, {"isOk", o_isOk, 0}, {"is_ok", o_isOk, 0}, {"isErr", o_isErr, 0},
    {"is_err", o_isErr, 0}, {"unwrap", o_unwrap, 0}, {"expect", o_expect, 0}, {"unwrapOr", o_unwrapOr, 0},
    {"unwrap_or", o_unwrapOr, 0}, {"unwrapOrElse", o_unwrapOrElse, 0}, {"unwrapErr", o_unwrapErr, 0}, {"map", o_map, 0},
    {"mapErr", o_mapErr, 0}, {"andThen", o_andThen, 0}, {"flatMap", o_andThen, 0}, {"orElse", o_orElse, 0},
    {"ok", o_ok, 0}, {"err", o_err, 0}, {"value", o_value, 1}, {NULL, NULL, 0}
};
static MEnt NUM_M[] = {
    {"abs", n_abs, 0}, {"round", n_round, 0}, {"floor", n_floor, 0}, {"ceil", n_ceil, 0}, {"sqrt", n_sqrt, 0},
    {"toString", n_toStr, 0}, {"toStr", n_toStr, 0}, {"toFixed", n_toFixed, 0}, {"toInt", n_toInt, 0},
    {"toFloat", n_toFloat, 0}, {"clamp", n_clamp, 0}, {"isNan", n_isNan, 0}, {"pow", n_pow, 0}, {"times", n_times, 0},
    {NULL, NULL, 0}
};
static MEnt CHAN_M[] = {
    {"send", c_send, 0}, {"recv", c_recv, 0}, {"receive", c_recv, 0}, {"tryRecv", c_tryRecv, 0}, {"close", c_close, 0},
    {"len", c_len, 1}, {"isClosed", c_isClosed, 0}, {NULL, NULL, 0}
};
static MEnt RANGE_M[] = { {"len", r_len, 1}, {"length", r_len, 1}, {"step", r_step, 0}, {NULL, NULL, 0} };

static void mtab_init(MEnt *t) { for (; t->name; t++) if (!t->sym) t->sym = sym_c(t->name); }
static MEnt *mtab_find(MEnt *t, Sym *name) { for (; t->name; t++) if (t->sym == name) return t; return NULL; }

extern Value tensor_method(Ctx *T, Value obj, Sym *name, Args *a, int *found);

static Value call_ment(Ctx *T, MEnt *m, Value obj, Args *a, Sym *name) {
    if (a->argc == -1) {
        if (m->prop) { Args z; memset(&z, 0, sizeof z); return m->fn(T, obj, &z); }
        return mk_builtin_sym(name, m->fn, obj);
    }
    return m->fn(T, obj, a);
}

Value builtin_method(Ctx *T, Value obj, Sym *name, Args *a, int *found) {
    MEnt *m = NULL;
    *found = 0;
    (void)r_contains;
    switch (obj.t) {
    case T_STR: m = mtab_find(STR_M, name); break;
    case T_LIST: m = mtab_find(LIST_M, name); break;
    case T_TUPLE: case T_RANGE:
        if (obj.t == T_RANGE) {
            m = mtab_find(RANGE_M, name);
            if (m) break;
            if (name == sym_c("contains")) {
                *found = 1;
                if (a->argc == -1) return mk_builtin_sym(name, l_contains, iter_to_list(T, obj));
                {
                    Range *r = AS_RANGE(obj);
                    Value x = argn(a, 0, NULL);
                    int64_t v;
                    if (!IS_NUM(x)) return v_bool(0);
                    v = num_i(x);
                    if (r->step > 0) return v_bool(v >= r->start && (r->inclusive ? v <= r->end : v < r->end) && (v - r->start) % r->step == 0);
                    return v_bool(v <= r->start && (r->inclusive ? v >= r->end : v > r->end) && (r->start - v) % (-r->step) == 0);
                }
            }
        }
        m = mtab_find(LIST_M, name);
        if (m) {
            /* non-mutating list methods work on tuples and ranges via a list copy */
            Value l = iter_to_list(T, obj);
            CHECK(T);
            *found = 1;
            return call_ment(T, m, l, a, name);
        }
        break;
    case T_MAP: m = mtab_find(MAP_M, name); break;
    case T_SOME: case T_OK: case T_ERR: case T_NONE: m = mtab_find(OPT_M, name); break;
    case T_INT: case T_FLOAT: case T_BOOL: m = mtab_find(NUM_M, name); break;
    case T_CHAN: m = mtab_find(CHAN_M, name); break;
    case T_TENSOR: case T_DUAL: return tensor_method(T, obj, name, a, found);
    default: break;
    }
    if (!m) return NONEV;
    *found = 1;
    return call_ment(T, m, obj, a, name);
}

/* ═══════════════════════════ modules ══════════════════════════════════ */
Module *module_new(const char *name) {
    Module *m = (Module *)gc_alloc(sizeof(Module), GC_SCAN);
    m->name = sym_c(name);
    m->env = env_new(NULL);
    return m;
}
void module_add(Module *m, const char *name, Value v) { env_define(m->env, sym_c(name), v, 0); }
void module_fn(Module *m, const char *name, BuiltinFn fn) {
    char full[128];
    snprintf(full, sizeof full, "%s.%s", m->name->name, name);
    env_define(m->env, sym_c(name), mk_builtin(full, fn, v_none()), 0);
}

static void def(Interp *I, const char *name, BuiltinFn fn) { env_define(I->builtins, sym_c(name), mk_builtin(name, fn, v_none()), 0); }

void builtins_install(Interp *I) {
    Module *sh;
    mtab_init(STR_M); mtab_init(LIST_M); mtab_init(MAP_M); mtab_init(OPT_M); mtab_init(NUM_M); mtab_init(CHAN_M); mtab_init(RANGE_M);
    def(I, "println", bi_println); def(I, "print", bi_print); def(I, "eprintln", bi_eprintln); def(I, "eprint", bi_eprint);
    def(I, "readln", bi_readln); def(I, "input", bi_readln); def(I, "readlines", bi_readlines); def(I, "readAll", bi_readall);
    def(I, "int", bi_int); def(I, "float", bi_float); def(I, "str", bi_str); def(I, "bool", bi_bool);
    def(I, "list", bi_list); def(I, "tuple", bi_tuple); def(I, "dict", bi_map_ctor); def(I, "bytes", bi_bytes);
    def(I, "chr", bi_chr); def(I, "ord", bi_ord);
    def(I, "isInt", bi_isInt); def(I, "isFloat", bi_isFloat); def(I, "isNum", bi_isNum); def(I, "isStr", bi_isStr);
    def(I, "isBool", bi_isBool); def(I, "isList", bi_isList); def(I, "isMap", bi_isMap); def(I, "isNone", bi_isNone);
    def(I, "isSome", bi_isSome); def(I, "isOk", bi_isOk); def(I, "isErr", bi_isErr); def(I, "isFn", bi_isFn);
    def(I, "typeof", bi_typeof); def(I, "type", bi_type);
    def(I, "len", bi_len); def(I, "range", bi_range); def(I, "zip", bi_zip); def(I, "enumerate", bi_enumerate);
    def(I, "map", bi_map); def(I, "filter", bi_filter); def(I, "reduce", bi_reduce); def(I, "sorted", bi_sorted);
    def(I, "reversed", bi_reversed); def(I, "any", bi_any); def(I, "all", bi_all); def(I, "sum", bi_sum);
    def(I, "min", bi_min); def(I, "max", bi_max); def(I, "abs", bi_abs); def(I, "round", bi_round);
    def(I, "pow", bi_pow); def(I, "divmod", bi_divmod);
    def(I, "exit", bi_exit); def(I, "panic", bi_panic); def(I, "assert", bi_assert); def(I, "assertEq", bi_assertEq);
    def(I, "copy", bi_copy); def(I, "id", bi_id); def(I, "hash", bi_hash); def(I, "repr", bi_repr);
    def(I, "sleep", bi_sleep); def(I, "format", bi_format);
    def(I, "chan", bi_chan); def(I, "recv", bi_recv); def(I, "send", bi_send);
    def(I, "some", bi_some); def(I, "ok", bi_ok); def(I, "err", bi_err);
    sh = module_new("shell");
    module_fn(sh, "run", sh_run);
    module_fn(sh, "status", sh_status);
    module_fn(sh, "stderr", sh_stderr);
    module_fn(sh, "quote", sh_quote);
    module_fn(sh, "which", sh_which);
    env_define(I->builtins, sym_c("shell"), v_obj(T_MODULE, sh), 0);
    mod_core_install(I);
    mod_ml_install(I);
    mod_net_install(I);
    mod_ffi_install(I);
}
