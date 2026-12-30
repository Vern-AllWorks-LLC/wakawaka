/* value.c — symbols, strings, collections, printing and formatting. */
#include "waka.h"
#include <math.h>
#include <ctype.h>
#include <float.h>

/* ═══════════════════════════ string builder ═══════════════════════════ */
void sb_init(SB *b) { b->buf = NULL; b->len = 0; b->cap = 0; }
void sb_free(SB *b) { free(b->buf); b->buf = NULL; b->len = b->cap = 0; }
static void sb_grow(SB *b, size_t need) {
    if (b->len + need + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 64;
        while (nc < b->len + need + 1) nc *= 2;
        b->buf = (char *)realloc(b->buf, nc);
        b->cap = nc;
    }
}
void sb_putc(SB *b, char c) { sb_grow(b, 1); b->buf[b->len++] = c; b->buf[b->len] = 0; }
void sb_put(SB *b, const char *s, size_t n) {
    if (!n) { if (!b->buf) sb_grow(b, 0), b->buf[0] = 0; return; }
    sb_grow(b, n);
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = 0;
}
void sb_puts(SB *b, const char *s) { sb_put(b, s, strlen(s)); }
void sb_printf(SB *b, const char *fmt, ...) {
    va_list ap;
    int n;
    char tmp[256];
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof tmp) { sb_put(b, tmp, (size_t)n); return; }
    sb_grow(b, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(b->buf + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}
char *sb_take(SB *b) {
    char *r;
    if (!b->buf) { r = (char *)malloc(1); r[0] = 0; return r; }
    r = b->buf;
    b->buf = NULL; b->len = b->cap = 0;
    return r;
}

char *wk_strdup(const char *s) { size_t n = strlen(s); char *r = (char *)malloc(n + 1); memcpy(r, s, n + 1); return r; }
char *wk_strndup(const char *s, size_t n) { char *r = (char *)malloc(n + 1); memcpy(r, s, n); r[n] = 0; return r; }

/* ═══════════════════════════ symbols ══════════════════════════════════ */
#define SYM_BUCKETS 4096
static Sym *sym_table[SYM_BUCKETS];
static plat_mutex sym_lock;
static int sym_lock_init;

static uint32_t fnv1a(const char *s, size_t n) {
    uint32_t h = 2166136261u;
    size_t i;
    for (i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 16777619u; }
    return h ? h : 1;
}

Sym *sym_intern(const char *s, size_t len) {
    uint32_t h = fnv1a(s, len);
    Sym *e;
    if (!sym_lock_init) { plat_mutex_init(&sym_lock); sym_lock_init = 1; }
    plat_mutex_lock(&sym_lock);
    for (e = sym_table[h % SYM_BUCKETS]; e; e = e->next) {
        if (e->hash == h && e->len == len && !memcmp(e->name, s, len)) { plat_mutex_unlock(&sym_lock); return e; }
    }
    e = (Sym *)malloc(sizeof(Sym) + len);
    e->hash = h;
    e->len = (uint32_t)len;
    memcpy(e->name, s, len);
    e->name[len] = 0;
    e->str = str_new(s, len);
    gc_pin(e->str.u.p);
    e->next = sym_table[h % SYM_BUCKETS];
    sym_table[h % SYM_BUCKETS] = e;
    plat_mutex_unlock(&sym_lock);
    return e;
}
Sym *sym_c(const char *s) { return sym_intern(s, strlen(s)); }

/* ═══════════════════════════ strings ══════════════════════════════════ */
Value str_new(const char *s, size_t len) {
    Str *st = (Str *)gc_alloc(sizeof(Str) + len, GC_ATOMIC);
    st->len = (int64_t)len;
    st->cplen = -1;
    if (len) memcpy(st->data, s, len);
    st->data[len] = 0;
    return v_obj(T_STR, st);
}
Value str_c(const char *s) { return str_new(s, strlen(s)); }
Value str_fmt(const char *fmt, ...) {
    SB b;
    va_list ap;
    char tmp[1024];
    int n;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n >= 0 && (size_t)n < sizeof tmp) return str_new(tmp, (size_t)n);
    sb_init(&b);
    if (n > 0) {
        sb_grow(&b, (size_t)n);
        va_start(ap, fmt);
        vsnprintf(b.buf, (size_t)n + 1, fmt, ap);
        va_end(ap);
        b.len = (size_t)n;
    }
    {
        Value v = str_new(b.buf ? b.buf : "", b.len);
        sb_free(&b);
        return v;
    }
}
Value str_from_sb(SB *b) { Value v = str_new(b->buf ? b->buf : "", b->len); sb_free(b); return v; }
uint32_t str_hash(Str *s) { if (!s->hash) s->hash = fnv1a(s->data, (size_t)s->len); return s->hash; }
int64_t str_cplen(Str *s) {
    if (s->cplen < 0) {
        int64_t i, n = 0;
        for (i = 0; i < s->len; i++) if (((unsigned char)s->data[i] & 0xC0) != 0x80) n++;
        s->cplen = (int32_t)(n > 0x7fffffff ? 0x7fffffff : n);
        return n;
    }
    return s->cplen;
}
int str_eq_c(Value v, const char *s) { return v.t == T_STR && strcmp(AS_STR(v)->data, s) == 0; }
const char *cstr(Value v) { return v.t == T_STR ? AS_STR(v)->data : ""; }
const char *path_basename(const char *p) {
    const char *b = p, *s;
    for (s = p; *s; s++) if (*s == '/' || *s == '\\') b = s + 1;
    return b;
}

/* ═══════════════════════════ collections ══════════════════════════════ */
Value list_new(int64_t cap) {
    List *l = (List *)gc_alloc(sizeof(List), GC_SCAN);
    if (cap < 4) cap = 4;
    l->cap = cap;
    l->items = (Value *)gc_alloc(sizeof(Value) * (size_t)cap, GC_SCAN);
    return v_obj(T_LIST, l);
}
void list_push(Value lv, Value v) {
    List *l = AS_LIST(lv);
    if (l->len == l->cap) {
        int64_t nc = l->cap * 2;
        Value *ni = (Value *)gc_alloc(sizeof(Value) * (size_t)nc, GC_SCAN);
        memcpy(ni, l->items, sizeof(Value) * (size_t)l->len);
        l->items = ni;
        l->cap = nc;
    }
    l->items[l->len++] = v;
}
Value list_from(Value *items, int64_t n) {
    Value l = list_new(n);
    if (n) memcpy(AS_LIST(l)->items, items, sizeof(Value) * (size_t)n);
    AS_LIST(l)->len = n;
    return l;
}
Value tuple_new(int64_t n) {
    Tuple *t = (Tuple *)gc_alloc(sizeof(Tuple) + sizeof(Value) * (size_t)(n > 0 ? n : 0), GC_SCAN);
    t->len = n;
    return v_obj(T_TUPLE, t);
}
Value tuple_from(Value *items, int64_t n) {
    Value t = tuple_new(n);
    if (n) memcpy(AS_TUPLE(t)->items, items, sizeof(Value) * (size_t)n);
    return t;
}
Value range_new(int64_t a, int64_t b, int64_t step, int inclusive) {
    Range *r = (Range *)gc_alloc(sizeof(Range), GC_ATOMIC);
    r->start = a; r->end = b; r->step = step ? step : 1; r->inclusive = inclusive;
    return v_obj(T_RANGE, r);
}
int64_t range_len(Range *r) {
    int64_t end = r->inclusive ? (r->step > 0 ? r->end + 1 : r->end - 1) : r->end;
    if (r->step > 0) return end > r->start ? (end - r->start + r->step - 1) / r->step : 0;
    return r->start > end ? (r->start - end + (-r->step) - 1) / (-r->step) : 0;
}
int64_t range_at(Range *r, int64_t i) { return r->start + i * r->step; }
Value box_new(uint32_t t, Value v) {
    Box *b = (Box *)gc_alloc(sizeof(Box), GC_SCAN);
    b->v = v;
    return v_obj(t, b);
}

/* ── hashing ── */
static uint64_t mix64(uint64_t x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL; x ^= x >> 33;
    return x;
}
uint64_t value_hash(Value v, int *ok) {
    *ok = 1;
    switch (v.t) {
    case T_NONE: return 0x9e3779b97f4a7c15ULL;
    case T_BOOL: return mix64((uint64_t)v.u.i + 7);
    case T_INT: return mix64((uint64_t)v.u.i);
    case T_FLOAT: {
        double d = v.u.f;
        if (d == floor(d) && fabs(d) < 9.2e18) return mix64((uint64_t)(int64_t)d);
        { uint64_t bits; memcpy(&bits, &d, 8); return mix64(bits ^ 0x5555); }
    }
    case T_STR: return (uint64_t)str_hash(AS_STR(v)) * 0x100000001b3ULL;
    case T_TUPLE: {
        uint64_t h = 0x345678;
        int64_t i;
        for (i = 0; i < AS_TUPLE(v)->len; i++) {
            uint64_t eh = value_hash(AS_TUPLE(v)->items[i], ok);
            if (!*ok) return 0;
            h = mix64(h ^ eh) + (uint64_t)i;
        }
        return h;
    }
    case T_CLASS: case T_FUNC: case T_BUILTIN: case T_INST: case T_MODULE: case T_CHAN: case T_NATIVE:
        return mix64((uint64_t)(uintptr_t)v.u.p);
    default:
        *ok = 0;
        return 0;
    }
}

/* ── ordered hash map (insertion ordered, like Python dicts) ── */
Value map_new(void) {
    Map *m = (Map *)gc_alloc(sizeof(Map), GC_SCAN);
    return v_obj(T_MAP, m);
}

static void map_rebuild(Map *m, int64_t want_entries) {
    int64_t ncap = 8, icap, i, j;
    MapEnt *ne;
    while (ncap < want_entries) ncap *= 2;
    icap = ncap * 2;
    ne = (MapEnt *)gc_alloc(sizeof(MapEnt) * (size_t)ncap, GC_SCAN);
    for (i = 0, j = 0; i < m->used; i++) {
        if (m->ents[i].k.t == T__COUNT) continue;   /* deleted */
        ne[j++] = m->ents[i];
    }
    m->ents = ne;
    m->used = j;
    m->len = j;
    m->cap = ncap;
    m->icap = icap;
    m->idx = (int32_t *)gc_alloc(sizeof(int32_t) * (size_t)icap, GC_ATOMIC);
    for (i = 0; i < icap; i++) m->idx[i] = -1;
    for (i = 0; i < j; i++) {
        uint64_t s = ne[i].h & (uint64_t)(icap - 1);
        while (m->idx[s] >= 0) s = (s + 1) & (uint64_t)(icap - 1);
        m->idx[s] = (int32_t)i;
    }
}

static int64_t map_find(Map *m, Value k, uint64_t h) {
    uint64_t s;
    if (!m->icap) return -1;
    s = h & (uint64_t)(m->icap - 1);
    for (;;) {
        int32_t ix = m->idx[s];
        if (ix == -1) return -1;
        if (ix >= 0 && m->ents[ix].h == h && value_equal(m->ents[ix].k, k)) return ix;
        s = (s + 1) & (uint64_t)(m->icap - 1);
    }
}

int map_get(Ctx *T, Value mv, Value k, Value *out) {
    Map *m = AS_MAP(mv);
    int ok;
    uint64_t h = value_hash(k, &ok);
    int64_t ix;
    if (!ok) { if (T) rt_error_kind(T, "type", "unhashable map key of type %s", type_name(k)); return 0; }
    ix = map_find(m, k, h);
    if (ix < 0) return 0;
    if (out) *out = m->ents[ix].v;
    return 1;
}

int map_set(Ctx *T, Value mv, Value k, Value v) {
    Map *m = AS_MAP(mv);
    int ok;
    uint64_t h = value_hash(k, &ok), s;
    int64_t ix;
    if (!ok) { if (T) rt_error_kind(T, "type", "unhashable map key of type %s (use str, int, float, bool or tuple keys)", type_name(k)); return -1; }
    ix = map_find(m, k, h);
    if (ix >= 0) { m->ents[ix].v = v; return 0; }
    if (m->used + 1 > m->cap || (m->used + 1) * 2 > m->icap) map_rebuild(m, (m->len + 1) * 2);
    ix = m->used++;
    m->ents[ix].k = k;
    m->ents[ix].v = v;
    m->ents[ix].h = h;
    m->len++;
    s = h & (uint64_t)(m->icap - 1);
    while (m->idx[s] >= 0) s = (s + 1) & (uint64_t)(m->icap - 1);
    m->idx[s] = (int32_t)ix;
    return 0;
}

int map_del(Ctx *T, Value mv, Value k, Value *out) {
    Map *m = AS_MAP(mv);
    int ok;
    uint64_t h = value_hash(k, &ok), s;
    int64_t ix;
    if (!ok) { if (T) rt_error_kind(T, "type", "unhashable map key of type %s", type_name(k)); return 0; }
    ix = map_find(m, k, h);
    if (ix < 0) return 0;
    if (out) *out = m->ents[ix].v;
    s = h & (uint64_t)(m->icap - 1);
    while (m->idx[s] != ix) s = (s + 1) & (uint64_t)(m->icap - 1);
    m->idx[s] = -2;   /* tombstone */
    m->ents[ix].k.t = T__COUNT;
    m->ents[ix].v = v_none();
    m->len--;
    if (m->len == 0) { m->used = 0; map_rebuild(m, 8); }
    return 1;
}

Value map_get_c(Value m, const char *k) {
    Value out = v_none();
    Sym *s = sym_c(k);
    if (m.t == T_MAP) map_get(NULL, m, s->str, &out);
    return out;
}
void map_set_c(Value m, const char *k, Value v) { map_set(NULL, m, sym_c(k)->str, v); }

int map_iter(Value mv, int64_t *pos, Value *k, Value *v) {
    Map *m = AS_MAP(mv);
    while (*pos < m->used) {
        MapEnt *e = &m->ents[(*pos)++];
        if (e->k.t == T__COUNT) continue;
        if (k) *k = e->k;
        if (v) *v = e->v;
        return 1;
    }
    return 0;
}

/* ═══════════════════════════ equality / ordering ══════════════════════ */
int truthy(Value v) {
    switch (v.t) {
    case T_NONE: return 0;
    case T_BOOL: case T_INT: return v.u.i != 0;
    case T_FLOAT: return v.u.f != 0.0;
    case T_STR: return AS_STR(v)->len > 0;
    case T_LIST: return AS_LIST(v)->len > 0;
    case T_TUPLE: return AS_TUPLE(v)->len > 0;
    case T_MAP: return AS_MAP(v)->len > 0;
    case T_ERR: return 0;
    case T_RANGE: return range_len(AS_RANGE(v)) > 0;
    default: return 1;
    }
}

double num_f(Value v) {
    if (v.t == T_FLOAT) return v.u.f;
    if (v.t == T_INT || v.t == T_BOOL) return (double)v.u.i;
    if (v.t == T_DUAL) return AS_DUAL(v)->val;
    return 0.0;
}
int64_t num_i(Value v) {
    if (v.t == T_INT || v.t == T_BOOL) return v.u.i;
    if (v.t == T_FLOAT) return (int64_t)v.u.f;
    return 0;
}

static int seq_items(Value v, Value **items, int64_t *n) {
    if (v.t == T_LIST) { *items = AS_LIST(v)->items; *n = AS_LIST(v)->len; return 1; }
    if (v.t == T_TUPLE) { *items = AS_TUPLE(v)->items; *n = AS_TUPLE(v)->len; return 1; }
    return 0;
}

int value_equal(Value a, Value b) {
    if ((a.t == T_INT || a.t == T_FLOAT) && (b.t == T_INT || b.t == T_FLOAT)) {
        if (a.t == T_INT && b.t == T_INT) return a.u.i == b.u.i;
        return num_f(a) == num_f(b);
    }
    if (a.t != b.t) return 0;
    switch (a.t) {
    case T_NONE: return 1;
    case T_BOOL: return a.u.i == b.u.i;
    case T_STR: {
        Str *x = AS_STR(a), *y = AS_STR(b);
        return x == y || (x->len == y->len && (!x->hash || !y->hash || x->hash == y->hash) && !memcmp(x->data, y->data, (size_t)x->len));
    }
    case T_LIST: case T_TUPLE: {
        Value *ia = NULL, *ib = NULL;
        int64_t na = 0, nb = 0, i;
        seq_items(a, &ia, &na);
        seq_items(b, &ib, &nb);
        if (na != nb) return 0;
        for (i = 0; i < na; i++) if (!value_equal(ia[i], ib[i])) return 0;
        return 1;
    }
    case T_MAP: {
        int64_t pos = 0;
        Value k, v, o;
        if (AS_MAP(a)->len != AS_MAP(b)->len) return 0;
        while (map_iter(a, &pos, &k, &v)) {
            if (!map_get(NULL, b, k, &o) || !value_equal(v, o)) return 0;
        }
        return 1;
    }
    case T_RANGE: {
        Range *x = AS_RANGE(a), *y = AS_RANGE(b);
        return x->start == y->start && x->end == y->end && x->step == y->step && x->inclusive == y->inclusive;
    }
    case T_SOME: case T_OK: case T_ERR: return value_equal(AS_BOX(a)->v, AS_BOX(b)->v);
    case T_DUAL: return AS_DUAL(a)->val == AS_DUAL(b)->val && AS_DUAL(a)->deriv == AS_DUAL(b)->deriv;
    case T_TENSOR: {
        Tensor *x = AS_TENSOR(a), *y = AS_TENSOR(b);
        int64_t i;
        if (x->size != y->size || x->ndim != y->ndim) return 0;
        for (i = 0; i < x->size; i++) if (x->data[i] != y->data[i]) return 0;
        return 1;
    }
    case T_INST: {
        Inst *x = AS_INST(a), *y = AS_INST(b);
        int i;
        if (x == y) return 1;
        /* enum variants and plain structs compare structurally */
        if (x->cls != y->cls || !(x->cls->flags & (CLS_VARIANT | CLS_STRUCT))) return 0;
        if (x->n != y->n) return 0;
        for (i = 0; i < x->n; i++) {
            if (x->fields[i].name != y->fields[i].name || !value_equal(x->fields[i].v, y->fields[i].v)) return 0;
        }
        return 1;
    }
    case T_BOUND: return AS_BOUND(a)->fn.u.p == AS_BOUND(b)->fn.u.p && value_equal(AS_BOUND(a)->self, AS_BOUND(b)->self);
    default: return a.u.p == b.u.p;
    }
}

int value_compare(Ctx *T, Value a, Value b, int *ok) {
    *ok = 1;
    if (IS_NUM(a) && IS_NUM(b)) {
        if (a.t != T_FLOAT && b.t != T_FLOAT) return a.u.i < b.u.i ? -1 : a.u.i > b.u.i;
        {
            double x = num_f(a), y = num_f(b);
            if (x != x || y != y) { *ok = 2; return 0; }  /* NaN: all comparisons false */
            return x < y ? -1 : x > y;
        }
    }
    if (a.t == T_STR && b.t == T_STR) {
        Str *x = AS_STR(a), *y = AS_STR(b);
        size_t n = (size_t)(x->len < y->len ? x->len : y->len);
        int c = memcmp(x->data, y->data, n);
        if (c) return c < 0 ? -1 : 1;
        return x->len < y->len ? -1 : x->len > y->len;
    }
    if ((a.t == T_LIST || a.t == T_TUPLE) && (b.t == T_LIST || b.t == T_TUPLE)) {
        Value *ia, *ib;
        int64_t na, nb, i;
        seq_items(a, &ia, &na);
        seq_items(b, &ib, &nb);
        for (i = 0; i < na && i < nb; i++) {
            int c;
            if (value_equal(ia[i], ib[i])) continue;
            c = value_compare(T, ia[i], ib[i], ok);
            return c;
        }
        return na < nb ? -1 : na > nb;
    }
    if (a.t == T_DUAL || b.t == T_DUAL) {
        double x = num_f(a), y = num_f(b);
        return x < y ? -1 : x > y;
    }
    if ((a.t == T_SOME && b.t == T_SOME) || (a.t == T_OK && b.t == T_OK) || (a.t == T_ERR && b.t == T_ERR))
        return value_compare(T, AS_BOX(a)->v, AS_BOX(b)->v, ok);
    if (a.t == T_NONE && b.t == T_NONE) return 0;
    *ok = 0;
    if (T) rt_error_kind(T, "type", "cannot compare %s with %s", type_name(a), type_name(b));
    return 0;
}

const char *type_name(Value v) {
    switch (v.t) {
    case T_NONE: return "none";
    case T_BOOL: return "bool";
    case T_INT: return "int";
    case T_FLOAT: return "float";
    case T_STR: return "str";
    case T_LIST: return "list";
    case T_TUPLE: return "tuple";
    case T_MAP: return "map";
    case T_RANGE: return "range";
    case T_SOME: return "some";
    case T_OK: return "ok";
    case T_ERR: return "err";
    case T_FUNC: case T_BUILTIN: case T_BOUND: return "fn";
    case T_CLASS: return "class";
    case T_INST: return AS_INST(v)->cls->name->name;
    case T_MODULE: return "module";
    case T_CHAN: return "chan";
    case T_TENSOR: return "tensor";
    case T_DUAL: return "dual";
    case T_NATIVE: return AS_NATIVE(v)->type->name;
    default: return "unknown";
    }
}

/* ═══════════════════════════ float formatting ═════════════════════════ */
/* shortest round-trip digits like Python repr(float) */
void fmt_float(double d, SB *sb) {
    char buf[64], digits[40];
    int prec, exp10, nd, i, neg;
    char *e;
    if (d != d) { sb_puts(sb, "nan"); return; }
    if (d == HUGE_VAL) { sb_puts(sb, "inf"); return; }
    if (d == -HUGE_VAL) { sb_puts(sb, "-inf"); return; }
    if (d == 0) { sb_puts(sb, signbit(d) ? "-0.0" : "0.0"); return; }
    for (prec = 1; prec <= 17; prec++) {
        snprintf(buf, sizeof buf, "%.*e", prec - 1, d);
        if (strtod(buf, NULL) == d) break;
    }
    /* buf: [-]D.DDDDe[+-]XX */
    neg = buf[0] == '-';
    e = strchr(buf, 'e');
    exp10 = atoi(e + 1);
    nd = 0;
    for (i = neg; buf + i < e; i++) if (buf[i] != '.') digits[nd++] = buf[i];
    while (nd > 1 && digits[nd - 1] == '0') nd--;
    digits[nd] = 0;
    if (neg) sb_putc(sb, '-');
    if (exp10 < -4 || exp10 >= 16) {
        sb_putc(sb, digits[0]);
        if (nd > 1) { sb_putc(sb, '.'); sb_put(sb, digits + 1, (size_t)(nd - 1)); }
        sb_printf(sb, "e%c%02d", exp10 < 0 ? '-' : '+', exp10 < 0 ? -exp10 : exp10);
    } else if (exp10 < 0) {
        sb_puts(sb, "0.");
        for (i = 0; i < -exp10 - 1; i++) sb_putc(sb, '0');
        sb_put(sb, digits, (size_t)nd);
    } else {
        if (nd <= exp10 + 1) {
            sb_put(sb, digits, (size_t)nd);
            for (i = nd; i <= exp10; i++) sb_putc(sb, '0');
            sb_puts(sb, ".0");
        } else {
            sb_put(sb, digits, (size_t)(exp10 + 1));
            sb_putc(sb, '.');
            sb_put(sb, digits + exp10 + 1, (size_t)(nd - exp10 - 1));
        }
    }
}

/* ═══════════════════════════ str() / repr() ═══════════════════════════ */
static void repr_string(SB *sb, const char *s, size_t n) {
    size_t i;
    sb_putc(sb, '"');
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"': sb_puts(sb, "\\\""); break;
        case '\\': sb_puts(sb, "\\\\"); break;
        case '\n': sb_puts(sb, "\\n"); break;
        case '\t': sb_puts(sb, "\\t"); break;
        case '\r': sb_puts(sb, "\\r"); break;
        case 0: sb_puts(sb, "\\0"); break;
        default:
            if (c < 32 || c == 127) sb_printf(sb, "\\x%02x", c);
            else sb_putc(sb, (char)c);
        }
    }
    sb_putc(sb, '"');
}

static void value_fmt(Ctx *T, Value v, SB *sb, int repr, int depth);

static void seq_fmt(Ctx *T, Value *items, int64_t n, SB *sb, int repr, int depth, char open, char close) {
    int64_t i;
    sb_putc(sb, open);
    for (i = 0; i < n; i++) {
        if (i) sb_puts(sb, ", ");
        value_fmt(T, items[i], sb, repr, depth + 1);
    }
    sb_putc(sb, close);
}

static int inst_is_hidden_field(Sym *s) { return s->name[0] == '_' && s->name[1] == '_'; }

static void value_fmt(Ctx *T, Value v, SB *sb, int repr, int depth) {
    if (depth > 40) { sb_puts(sb, "..."); return; }
    switch (v.t) {
    case T_NONE: sb_puts(sb, "none"); return;
    case T_BOOL: sb_puts(sb, v.u.i ? "true" : "false"); return;
    case T_INT: sb_printf(sb, "%lld", (long long)v.u.i); return;
    case T_FLOAT: fmt_float(v.u.f, sb); return;
    case T_STR:
        if (repr) repr_string(sb, AS_STR(v)->data, (size_t)AS_STR(v)->len);
        else sb_put(sb, AS_STR(v)->data, (size_t)AS_STR(v)->len);
        return;
    case T_LIST: seq_fmt(T, AS_LIST(v)->items, AS_LIST(v)->len, sb, repr, depth, '[', ']'); return;
    case T_TUPLE: seq_fmt(T, AS_TUPLE(v)->items, AS_TUPLE(v)->len, sb, repr, depth, '(', ')'); return;
    case T_MAP: {
        int64_t pos = 0;
        Value k, val;
        int first = 1;
        sb_putc(sb, '{');
        while (map_iter(v, &pos, &k, &val)) {
            if (!first) sb_puts(sb, ", ");
            first = 0;
            value_fmt(T, k, sb, repr, depth + 1);
            sb_puts(sb, ": ");
            value_fmt(T, val, sb, repr, depth + 1);
        }
        sb_putc(sb, '}');
        return;
    }
    case T_RANGE: {
        Range *r = AS_RANGE(v);
        sb_printf(sb, "%lld%s%lld", (long long)r->start, r->inclusive ? "..=" : "..", (long long)r->end);
        if (r->step != 1) sb_printf(sb, " step %lld", (long long)r->step);
        return;
    }
    case T_SOME: case T_OK: case T_ERR:
        sb_puts(sb, v.t == T_SOME ? "some(" : v.t == T_OK ? "ok(" : "err(");
        value_fmt(T, AS_BOX(v)->v, sb, repr, depth + 1);
        sb_putc(sb, ')');
        return;
    case T_FUNC: sb_printf(sb, "<fn %s>", AS_FUNC(v)->name ? AS_FUNC(v)->name->name : "<closure>"); return;
    case T_BUILTIN: sb_printf(sb, "<builtin %s>", AS_BUILTIN(v)->name ? AS_BUILTIN(v)->name->name : "?"); return;
    case T_BOUND: {
        Value f = AS_BOUND(v)->fn;
        sb_printf(sb, "<bound method %s>", f.t == T_FUNC && AS_FUNC(f)->name ? AS_FUNC(f)->name->name : "?");
        return;
    }
    case T_CLASS: {
        Class *c = AS_CLASS(v);
        sb_printf(sb, "<%s %s>", (c->flags & CLS_ENUM) ? "enum" : (c->flags & CLS_INTERFACE) ? "interface" : "class", c->name->name);
        return;
    }
    case T_INST: {
        Inst *in = AS_INST(v);
        Class *c = in->cls;
        int i, shown = 0;
        if (T && c->nmethods) {
            /* user-defined toString / str */
            int k;
            for (k = 0; k < c->nmethods; k++) {
                if (!strcmp(c->methods[k].name->name, "toString") || !strcmp(c->methods[k].name->name, "__str__")) {
                    Value b = box_new(T_BOUND, v_none());
                    Value r;
                    Bound *bd = (Bound *)gc_alloc(sizeof(Bound), GC_SCAN);
                    (void)b;
                    bd->fn = c->methods[k].v;
                    bd->self = v;
                    r = call0(T, v_obj(T_BOUND, bd));
                    if (T->sig) return;
                    if (r.t == T_STR) { sb_put(sb, AS_STR(r)->data, (size_t)AS_STR(r)->len); return; }
                }
            }
        }
        if (c->flags & CLS_VARIANT) {
            Value val = v_none();
            int has = 0;
            sb_puts(sb, c->name->name);
            for (i = 0; i < in->n; i++) if (in->fields[i].name == S_value) { val = in->fields[i].v; has = 1; }
            if (has) {
                if (c->nvariant_fields > 1 && (val.t == T_LIST || val.t == T_TUPLE)) {
                    Value *items;
                    int64_t n;
                    seq_items(val, &items, &n);
                    seq_fmt(T, items, n, sb, 1, depth, '(', ')');
                } else {
                    sb_putc(sb, '(');
                    value_fmt(T, val, sb, 1, depth + 1);
                    sb_putc(sb, ')');
                }
            }
            return;
        }
        sb_puts(sb, c->name->name);
        sb_puts(sb, " {");
        for (i = 0; i < in->n; i++) {
            if (inst_is_hidden_field(in->fields[i].name)) continue;
            sb_puts(sb, shown ? ", " : " ");
            shown = 1;
            sb_puts(sb, in->fields[i].name->name);
            sb_puts(sb, ": ");
            value_fmt(T, in->fields[i].v, sb, 1, depth + 1);
        }
        sb_puts(sb, shown ? " }" : "}");
        return;
    }
    case T_MODULE: sb_printf(sb, "<module %s>", AS_MODULE(v)->name->name); return;
    case T_CHAN: sb_puts(sb, "chan<...>"); return;
    case T_TENSOR: {
        Tensor *t = AS_TENSOR(v);
        int64_t i;
        sb_puts(sb, "tensor([");
        if (t->size <= 10) {
            for (i = 0; i < t->size; i++) { if (i) sb_puts(sb, ", "); fmt_float(t->data[i], sb); }
        } else {
            for (i = 0; i < 5; i++) { if (i) sb_puts(sb, ", "); fmt_float(t->data[i], sb); }
            sb_puts(sb, ", ...");
            for (i = t->size - 2; i < t->size; i++) { sb_puts(sb, ", "); fmt_float(t->data[i], sb); }
        }
        sb_puts(sb, "]");
        sb_puts(sb, ")");
        return;
    }
    case T_DUAL:
        sb_puts(sb, "dual(");
        fmt_float(AS_DUAL(v)->val, sb);
        sb_puts(sb, ", ");
        fmt_float(AS_DUAL(v)->deriv, sb);
        sb_puts(sb, ")");
        return;
    case T_NATIVE: {
        Native *n = AS_NATIVE(v);
        if (n->type->tostr && T) { n->type->tostr(T, v, sb); return; }
        sb_printf(sb, "<%s>", n->type->name);
        return;
    }
    default: sb_puts(sb, "<?>"); return;
    }
}

void value_str(Ctx *T, Value v, SB *sb) { value_fmt(T, v, sb, 0, 0); }
void value_repr(Ctx *T, Value v, SB *sb) { value_fmt(T, v, sb, 1, 0); }

Value to_str(Ctx *T, Value v) {
    SB sb;
    if (v.t == T_STR) return v;
    sb_init(&sb);
    value_str(T, v, &sb);
    return str_from_sb(&sb);
}

/* ═══════════════════════════ format spec ══════════════════════════════ */
/* Python format-spec mini language: [[fill]align][sign][#][0][width][,|_][.precision][type] */
static void utf8_put_cp(SB *sb, const char *s, size_t n) { sb_put(sb, s, n); }

static size_t cp_count(const char *s, size_t n) {
    size_t i, c = 0;
    for (i = 0; i < n; i++) if (((unsigned char)s[i] & 0xC0) != 0x80) c++;
    return c;
}

static void group_digits(SB *out, const char *digits, size_t n, char sep) {
    size_t i, lead = n % 3;
    for (i = 0; i < n; i++) {
        if (i && (i - lead) % 3 == 0 && (i >= lead)) {
            if (!(i == lead && lead == 0)) sb_putc(out, sep);
        }
        sb_putc(out, digits[i]);
    }
}

int format_spec(Ctx *T, Value v, const char *spec, size_t speclen, SB *sb) {
    char fill[8] = " ";
    size_t filllen = 1;
    char align = 0, sign = '-', type = 0, grouping = 0;
    int alt = 0, zero = 0;
    long width = -1, prec = -1;
    size_t i = 0;
    SB body;
    const char *prefix = "";
    char signch = 0;
    if (speclen == 0) { value_str(T, v, sb); return 0; }
    /* fill + align */
    {
        size_t cl = 1;
        unsigned char c0 = (unsigned char)spec[0];
        if (c0 >= 0xC0) { cl = c0 >= 0xF0 ? 4 : c0 >= 0xE0 ? 3 : 2; }
        if (speclen > cl && strchr("<>^=", spec[cl])) {
            memcpy(fill, spec, cl); fill[cl] = 0; filllen = cl;
            align = spec[cl];
            i = cl + 1;
        } else if (strchr("<>^=", spec[0])) {
            align = spec[0];
            i = 1;
        }
    }
    if (i < speclen && strchr("+- ", spec[i])) sign = spec[i++];
    if (i < speclen && spec[i] == 'z') i++;
    if (i < speclen && spec[i] == '#') { alt = 1; i++; }
    if (i < speclen && spec[i] == '0') { zero = 1; i++; }
    if (i < speclen && isdigit((unsigned char)spec[i])) {
        width = 0;
        while (i < speclen && isdigit((unsigned char)spec[i])) width = width * 10 + (spec[i++] - '0');
    }
    if (i < speclen && (spec[i] == ',' || spec[i] == '_')) grouping = spec[i++];
    if (i < speclen && spec[i] == '.') {
        i++;
        prec = 0;
        if (i >= speclen || !isdigit((unsigned char)spec[i])) goto bad;
        while (i < speclen && isdigit((unsigned char)spec[i])) prec = prec * 10 + (spec[i++] - '0');
    }
    if (i < speclen) type = spec[i++];
    if (i < speclen) goto bad;
    if (zero && !align) { align = '='; fill[0] = '0'; fill[1] = 0; filllen = 1; }

    sb_init(&body);
    if (v.t == T_BOOL && !type) v = str_c(v.u.i ? "true" : "false");
    if ((v.t == T_INT || v.t == T_BOOL) && (!type || strchr("dbBoxXnc", type))) {
        int64_t x = v.u.i;
        uint64_t ux = x < 0 ? (uint64_t)(-(x + 1)) + 1 : (uint64_t)x;
        char digs[80];
        int nd = 0;
        if (type == 'c') { char tmp[8]; SB t2; sb_init(&t2); (void)tmp; { extern void wk_put_utf8(SB *, uint32_t); wk_put_utf8(&t2, (uint32_t)x); } sb_put(&body, t2.buf, t2.len); sb_free(&t2); goto pad; }
        if (x < 0) signch = '-';
        else if (sign == '+') signch = '+';
        else if (sign == ' ') signch = ' ';
        {
            int base = type == 'b' ? 2 : type == 'o' ? 8 : (type == 'x' || type == 'X') ? 16 : 10;
            const char *dc = type == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
            if (ux == 0) digs[nd++] = '0';
            while (ux) { digs[nd++] = dc[ux % (uint64_t)base]; ux /= (uint64_t)base; }
            if (alt) prefix = base == 2 ? "0b" : base == 8 ? "0o" : base == 16 ? (type == 'X' ? "0X" : "0x") : "";
        }
        {
            char rev[80];
            int k;
            for (k = 0; k < nd; k++) rev[k] = digs[nd - 1 - k];
            if (grouping && (type == 0 || type == 'd' || type == 'n')) group_digits(&body, rev, (size_t)nd, grouping);
            else if (grouping) {
                /* group by 4 for bin/hex/oct with '_' */
                int lead = nd % 4;
                for (k = 0; k < nd; k++) { if (k && (k - lead) % 4 == 0) sb_putc(&body, '_'); sb_putc(&body, rev[k]); }
            } else sb_put(&body, rev, (size_t)nd);
        }
    } else if (IS_NUM(v) || v.t == T_DUAL) {
        double d = num_f(v);
        char buf[512];
        char t = type ? type : 0;
        int upper = 0;
        if (t == 'd' || t == 'n') {
            if (d != floor(d)) { sb_free(&body); rt_error_kind(T, "value", "format code 'd' needs an integer, got %g", d); return -1; }
            v = v_int((int64_t)d);
            return format_spec(T, v, spec, speclen, sb);
        }
        if (strchr("EFG", t ? t : 'x')) upper = 1;
        if (d < 0 || (d == 0 && signbit(d))) { signch = '-'; d = -d; }
        else if (sign == '+') signch = '+';
        else if (sign == ' ') signch = ' ';
        if (d != d) snprintf(buf, sizeof buf, upper ? "NAN" : "nan");
        else if (d == HUGE_VAL) snprintf(buf, sizeof buf, upper ? "INF" : "inf");
        else if (t == 'f' || t == 'F') snprintf(buf, sizeof buf, "%.*f", (int)(prec < 0 ? 6 : prec), d);
        else if (t == 'e' || t == 'E') snprintf(buf, sizeof buf, t == 'e' ? "%.*e" : "%.*E", (int)(prec < 0 ? 6 : prec), d);
        else if (t == '%') { snprintf(buf, sizeof buf, "%.*f%%", (int)(prec < 0 ? 6 : prec), d * 100.0); }
        else if (t == 'g' || t == 'G') {
            int p = (int)(prec < 0 ? 6 : prec == 0 ? 1 : prec);
            snprintf(buf, sizeof buf, alt ? (t == 'g' ? "%#.*g" : "%#.*G") : (t == 'g' ? "%.*g" : "%.*G"), p, d);
        } else if (t == 0) {
            if (prec < 0) { SB fb; sb_init(&fb); fmt_float(d, &fb); snprintf(buf, sizeof buf, "%s", fb.buf); sb_free(&fb); }
            else {
                /* like 'g' but always keeps at least one digit after the point when not exponent */
                int p = (int)(prec == 0 ? 1 : prec);
                snprintf(buf, sizeof buf, "%.*g", p, d);
                if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'n') && !strchr(buf, 'i')) strcat(buf, ".0");
            }
        } else goto bad_type;
        if (grouping) {
            char *dot = strchr(buf, '.'), *ex = strchr(buf, 'e');
            size_t intlen = dot ? (size_t)(dot - buf) : ex ? (size_t)(ex - buf) : strlen(buf);
            group_digits(&body, buf, intlen, grouping);
            sb_puts(&body, buf + intlen);
        } else sb_puts(&body, buf);
    } else {
        /* strings and everything else */
        if (type && type != 's') { if (v.t == T_STR) goto bad_type; }
        if (v.t == T_STR) sb_put(&body, AS_STR(v)->data, (size_t)AS_STR(v)->len);
        else value_str(T, v, &body);
        if (T && T->sig) { sb_free(&body); return -1; }
        if (prec >= 0) {
            /* truncate to prec code points */
            size_t k = 0, cps = 0;
            while (k < body.len && cps < (size_t)prec) {
                k++;
                while (k < body.len && ((unsigned char)body.buf[k] & 0xC0) == 0x80) k++;
                cps++;
            }
            body.len = k;
            if (body.buf) body.buf[k] = 0;
        }
        if (!align) align = '<';
    }
pad:
    {
        size_t blen = cp_count(body.buf ? body.buf : "", body.len) + (signch ? 1 : 0) + strlen(prefix);
        long padn = width > (long)blen ? width - (long)blen : 0;
        long left = 0, right = 0, k;
        if (!align) align = '>';
        if (align == '<') right = padn;
        else if (align == '>') left = padn;
        else if (align == '^') { left = padn / 2; right = padn - left; }
        if (align == '=') {
            if (signch) sb_putc(sb, signch);
            sb_puts(sb, prefix);
            for (k = 0; k < padn; k++) utf8_put_cp(sb, fill, filllen);
        } else {
            for (k = 0; k < left; k++) utf8_put_cp(sb, fill, filllen);
            if (signch) sb_putc(sb, signch);
            sb_puts(sb, prefix);
        }
        sb_put(sb, body.buf ? body.buf : "", body.len);
        for (k = 0; k < right; k++) utf8_put_cp(sb, fill, filllen);
    }
    sb_free(&body);
    return 0;
bad_type:
    sb_free(&body);
    rt_error_kind(T, "value", "unknown format code '%c' for value of type %s", type, type_name(v));
    return -1;
bad:
    rt_error_kind(T, "value", "invalid format spec '%.*s'", (int)speclen, spec);
    return -1;
}

void wk_put_utf8(SB *b, uint32_t cp) {
    if (cp < 0x80) sb_putc(b, (char)cp);
    else if (cp < 0x800) { sb_putc(b, (char)(0xC0 | (cp >> 6))); sb_putc(b, (char)(0x80 | (cp & 0x3F))); }
    else if (cp < 0x10000) {
        sb_putc(b, (char)(0xE0 | (cp >> 12))); sb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else {
        sb_putc(b, (char)(0xF0 | (cp >> 18))); sb_putc(b, (char)(0x80 | ((cp >> 12) & 0x3F)));
        sb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F))); sb_putc(b, (char)(0x80 | (cp & 0x3F)));
    }
}
