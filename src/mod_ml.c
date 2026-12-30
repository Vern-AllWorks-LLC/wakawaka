/* mod_ml.c — tensors, autodiff, pipelines, model files, classic ML, DataFrame, plotting, GPU detection. */
#include "waka.h"
#include <math.h>
#include <ctype.h>

#define A0 argn(a, 0, NULL)
#define A1 argn(a, 1, NULL)
#define A2 argn(a, 2, NULL)
#define FN(name) static Value name(Ctx *T, Value self, Args *a)

/* ═══════════════════════════ tensors ══════════════════════════════════ */
Value tensor_new(int ndim, const int64_t *shape) {
    Tensor *t = (Tensor *)gc_alloc(sizeof(Tensor), GC_SCAN);
    int i;
    if (ndim > 8) ndim = 8;
    t->ndim = ndim;
    t->size = 1;
    for (i = 0; i < ndim; i++) { t->shape[i] = shape[i]; t->size *= shape[i]; }
    if (ndim == 0) t->size = 1;
    t->data = (double *)gc_alloc(sizeof(double) * (size_t)(t->size ? t->size : 1), GC_ATOMIC);
    return v_obj(T_TENSOR, t);
}
static Value tensor_1d(int64_t n) { return tensor_new(1, &n); }
static Value tensor_like(Tensor *t) { return tensor_new(t->ndim, t->shape); }

static int infer_shape(Value v, int64_t *shape, int depth, int *ndim) {
    Value *items;
    int64_t n, i;
    if (v.t == T_TENSOR) {
        Tensor *t = AS_TENSOR(v);
        int k;
        for (k = 0; k < t->ndim && depth + k < 8; k++) shape[depth + k] = t->shape[k];
        if (depth + t->ndim > *ndim) *ndim = depth + t->ndim;
        return 0;
    }
    if (v.t != T_LIST && v.t != T_TUPLE) { if (depth > *ndim) *ndim = depth; return IS_NUM(v) || v.t == T_DUAL ? 0 : -1; }
    items = v.t == T_LIST ? AS_LIST(v)->items : AS_TUPLE(v)->items;
    n = v.t == T_LIST ? AS_LIST(v)->len : AS_TUPLE(v)->len;
    if (depth >= 8) return -1;
    shape[depth] = n;
    if (depth + 1 > *ndim) *ndim = depth + 1;
    for (i = 0; i < n; i++) {
        int sub = depth + 1;
        if (items[i].t == T_LIST || items[i].t == T_TUPLE || items[i].t == T_TENSOR) {
            int64_t sh2[8];
            int nd2 = 0;
            memcpy(sh2, shape, sizeof sh2);
            if (infer_shape(items[i], sh2, sub, &nd2) < 0) return -1;
            if (i == 0) { memcpy(shape, sh2, sizeof sh2); if (nd2 > *ndim) *ndim = nd2; }
        } else if (!IS_NUM(items[i]) && items[i].t != T_DUAL) return -1;
    }
    return 0;
}
static void flatten_into(Value v, double *out, int64_t *k, int64_t cap) {
    int64_t i, n;
    Value *items;
    if (v.t == T_TENSOR) { Tensor *t = AS_TENSOR(v); for (i = 0; i < t->size && *k < cap; i++) out[(*k)++] = t->data[i]; return; }
    if (v.t != T_LIST && v.t != T_TUPLE) { if (*k < cap) out[(*k)++] = num_f(v); return; }
    items = v.t == T_LIST ? AS_LIST(v)->items : AS_TUPLE(v)->items;
    n = v.t == T_LIST ? AS_LIST(v)->len : AS_TUPLE(v)->len;
    for (i = 0; i < n; i++) flatten_into(items[i], out, k, cap);
}
static Value tensor_from_value(Ctx *T, Value v) {
    int64_t shape[8];
    int ndim = 0;
    Value t;
    int64_t k = 0;
    if (v.t == T_TENSOR) return v;
    if (IS_NUM(v)) { t = tensor_1d(1); AS_TENSOR(t)->data[0] = num_f(v); return t; }
    if (v.t == T_RANGE) v = iter_to_list(T, v);
    memset(shape, 0, sizeof shape);
    if (infer_shape(v, shape, 0, &ndim) < 0) return rt_error_kind(T, "type", "tensor.from expects (nested) lists of numbers");
    t = tensor_new(ndim ? ndim : 1, shape);
    flatten_into(v, AS_TENSOR(t)->data, &k, AS_TENSOR(t)->size);
    if (k != AS_TENSOR(t)->size) {
        /* ragged input: flatten into a 1-D tensor */
        int64_t cap = 1 << 20, cnt = 0;
        double *buf = (double *)gc_alloc(sizeof(double) * (size_t)cap, GC_ATOMIC);
        Value flat;
        flatten_into(v, buf, &cnt, cap);
        flat = tensor_1d(cnt);
        memcpy(AS_TENSOR(flat)->data, buf, sizeof(double) * (size_t)cnt);
        return flat;
    }
    return t;
}

static Value to_tensor_arg(Ctx *T, Value v) { return v.t == T_TENSOR ? v : tensor_from_value(T, v); }

static double apply_op(int op, double x, double y, int *ok) {
    *ok = 1;
    switch (op) {
    case TK_PLUS: return x + y;
    case TK_MINUS: return x - y;
    case TK_STAR: return x * y;
    case TK_SLASH: return x / y;
    case TK_STARSTAR: return pow(x, y);
    case TK_PERCENT: return fmod(x, y);
    case TK_LT: return x < y;
    case TK_GT: return x > y;
    case TK_LTEQ: return x <= y;
    case TK_GTEQ: return x >= y;
    default: *ok = 0; return 0;
    }
}

/* broadcast two shapes (numpy rules) */
static int bcast_shape(Tensor *a, Tensor *b, int64_t *out, int *nd) {
    int n = a->ndim > b->ndim ? a->ndim : b->ndim, i;
    for (i = 0; i < n; i++) {
        int64_t da = i < n - a->ndim ? 1 : a->shape[i - (n - a->ndim)];
        int64_t db = i < n - b->ndim ? 1 : b->shape[i - (n - b->ndim)];
        if (da != db && da != 1 && db != 1) return -1;
        out[i] = da > db ? da : db;
    }
    *nd = n;
    return 0;
}
static int64_t bcast_index(Tensor *t, const int64_t *oshape, int ond, int64_t flat) {
    int64_t idx = 0, stride = 1;
    int d;
    for (d = ond - 1; d >= 0; d--) {
        int64_t coord = flat % oshape[d];
        int td = d - (ond - t->ndim);
        flat /= oshape[d];
        if (td >= 0) {
            if (t->shape[td] != 1) idx += coord * stride;
            stride *= t->shape[td];
        }
    }
    return idx;
}

static Value dual_new(double v, double d) {
    Dual *x = (Dual *)gc_alloc(sizeof(Dual), GC_ATOMIC);
    x->val = v;
    x->deriv = d;
    return v_obj(T_DUAL, x);
}
static Value dual_op(Ctx *T, int op, Value a, Value b) {
    double av = num_f(a), ad = a.t == T_DUAL ? AS_DUAL(a)->deriv : 0, bv = num_f(b), bd = b.t == T_DUAL ? AS_DUAL(b)->deriv : 0;
    switch (op) {
    case TK_PLUS: return dual_new(av + bv, ad + bd);
    case TK_MINUS: return dual_new(av - bv, ad - bd);
    case TK_STAR: return dual_new(av * bv, av * bd + ad * bv);
    case TK_SLASH:
        if (bv == 0) return rt_panic(T, "division by zero");
        return dual_new(av / bv, (ad * bv - av * bd) / (bv * bv));
    case TK_STARSTAR: {
        double v = pow(av, bv), d = 0;
        if (ad != 0) d += bv * pow(av, bv - 1) * ad;
        if (bd != 0 && av > 0) d += v * log(av) * bd;
        return dual_new(v, d);
    }
    case TK_LT: return v_bool(av < bv);
    case TK_GT: return v_bool(av > bv);
    case TK_LTEQ: return v_bool(av <= bv);
    case TK_GTEQ: return v_bool(av >= bv);
    case TK_EQEQ: return v_bool(av == bv);
    case TK_BANGEQ: return v_bool(av != bv);
    default: return rt_error_kind(T, "type", "operator %s is not supported on dual numbers", tok_op_str(op));
    }
}

Value tensor_binop(Ctx *T, int op, Value a, Value b, int *handled) {
    *handled = 1;
    if ((a.t == T_DUAL || b.t == T_DUAL) && a.t != T_TENSOR && b.t != T_TENSOR) {
        if ((a.t == T_DUAL || IS_NUM(a)) && (b.t == T_DUAL || IS_NUM(b))) return dual_op(T, op, a, b);
        *handled = 0;
        return NONEV;
    }
    if (op == TK_EQEQ || op == TK_BANGEQ) { *handled = 0; return NONEV; }
    {
        Value ta, tb, out;
        Tensor *x, *y, *o;
        int64_t oshape[8], i;
        int ond, ok;
        if (a.t != T_TENSOR && !IS_NUM(a) && a.t != T_LIST) { *handled = 0; return NONEV; }
        if (b.t != T_TENSOR && !IS_NUM(b) && b.t != T_LIST) { *handled = 0; return NONEV; }
        ta = to_tensor_arg(T, a);
        CHECK(T);
        tb = to_tensor_arg(T, b);
        CHECK(T);
        x = AS_TENSOR(ta); y = AS_TENSOR(tb);
        if (IS_NUM(a) || IS_NUM(b)) {
            Tensor *t = IS_NUM(a) ? y : x;
            double s = IS_NUM(a) ? num_f(a) : num_f(b);
            out = tensor_like(t);
            o = AS_TENSOR(out);
            for (i = 0; i < t->size; i++) {
                o->data[i] = IS_NUM(a) ? apply_op(op, s, t->data[i], &ok) : apply_op(op, t->data[i], s, &ok);
                if (!ok) return rt_error_kind(T, "type", "operator %s is not supported on tensors", tok_op_str(op));
            }
            return out;
        }
        if (x->size == y->size && x->ndim == y->ndim) {
            out = tensor_like(x);
            o = AS_TENSOR(out);
            for (i = 0; i < x->size; i++) {
                o->data[i] = apply_op(op, x->data[i], y->data[i], &ok);
                if (!ok) return rt_error_kind(T, "type", "operator %s is not supported on tensors", tok_op_str(op));
            }
            return out;
        }
        if (bcast_shape(x, y, oshape, &ond) < 0) {
            SB sb;
            Value m;
            int d;
            sb_init(&sb);
            sb_puts(&sb, "tensor shapes don't match: [");
            for (d = 0; d < x->ndim; d++) sb_printf(&sb, "%s%lld", d ? ", " : "", (long long)x->shape[d]);
            sb_puts(&sb, "] vs [");
            for (d = 0; d < y->ndim; d++) sb_printf(&sb, "%s%lld", d ? ", " : "", (long long)y->shape[d]);
            sb_puts(&sb, "]");
            m = str_from_sb(&sb);
            return rt_error_kind(T, "value", "%s", AS_STR(m)->data);
        }
        out = tensor_new(ond, oshape);
        o = AS_TENSOR(out);
        for (i = 0; i < o->size; i++) {
            o->data[i] = apply_op(op, x->data[bcast_index(x, oshape, ond, i)], y->data[bcast_index(y, oshape, ond, i)], &ok);
            if (!ok) return rt_error_kind(T, "type", "operator %s is not supported on tensors", tok_op_str(op));
        }
        return out;
    }
}

static Value shape_list(Tensor *t) {
    Value l = list_new(t->ndim);
    int i;
    for (i = 0; i < t->ndim; i++) list_push(l, v_int(t->shape[i]));
    return l;
}
static int shape_from_args(Ctx *T, Args *a, int from, int64_t *shape, int *nd) {
    int i;
    Value v = argn(a, from, NULL);
    *nd = 0;
    if (v.t == T_LIST || v.t == T_TUPLE) {
        Value l = iter_to_list(T, v);
        int64_t k;
        for (k = 0; k < AS_LIST(l)->len && k < 8; k++) shape[(*nd)++] = num_i(AS_LIST(l)->items[k]);
    } else {
        for (i = from; i < a->argc && *nd < 8; i++) {
            if (!IS_NUM(a->argv[i])) { rt_error_kind(T, "type", "tensor shape must be integers"); return -1; }
            shape[(*nd)++] = num_i(a->argv[i]);
        }
    }
    for (i = 0; i < *nd; i++) if (shape[i] < 0) { rt_error_kind(T, "value", "negative tensor dimension"); return -1; }
    if (*nd == 0) { shape[0] = 1; *nd = 1; }
    {
        double total = 1;
        for (i = 0; i < *nd; i++) total *= (double)shape[i];
        if (total > 5e8) { rt_error_kind(T, "limit", "tensor too large (%.0f elements)", total); return -1; }
    }
    return 0;
}

static Value filled(Ctx *T, Args *a, int from, double v) {
    int64_t shape[8];
    int nd;
    Value t;
    int64_t i;
    if (shape_from_args(T, a, from, shape, &nd) < 0) return NONEV;
    t = tensor_new(nd, shape);
    for (i = 0; i < AS_TENSOR(t)->size; i++) AS_TENSOR(t)->data[i] = v;
    return t;
}

FN(t_zeros) { (void)self; return filled(T, a, 0, 0.0); }
FN(t_ones) { (void)self; return filled(T, a, 0, 1.0); }
FN(t_fill) { double v = num_f(A1); Args b = *a; (void)self; b.argc = 1; return filled(T, &b, 0, v); }
FN(t_full) { return t_fill(T, self, a); }
FN(t_from) { (void)self; return tensor_from_value(T, A0); }
FN(t_linspace) {
    double lo = num_f(A0), hi = num_f(A1);
    int64_t n = num_i(A2), i;
    Value t;
    (void)self;
    if (n < 1) n = 1;
    t = tensor_1d(n);
    for (i = 0; i < n; i++) AS_TENSOR(t)->data[i] = n == 1 ? lo : lo + (hi - lo) * (double)i / (double)(n - 1);
    return t;
}
FN(t_arange) {
    double lo = 0, hi, st = 1;
    Value l = list_new(16), t;
    int64_t i;
    (void)self;
    if (a->argc == 1) hi = num_f(A0);
    else { lo = num_f(A0); hi = num_f(A1); if (a->argc > 2) st = num_f(A2); }
    if (st == 0) return rt_error_kind(T, "value", "tensor.arange step must not be zero");
    {
        double v = lo;
        int64_t n = 0;
        while ((st > 0 && v < hi) || (st < 0 && v > hi)) { list_push(l, v_float(v)); n++; v = lo + st * (double)n; if (n > 100000000) break; }
    }
    t = tensor_1d(AS_LIST(l)->len);
    for (i = 0; i < AS_LIST(l)->len; i++) AS_TENSOR(t)->data[i] = AS_LIST(l)->items[i].u.f;
    return t;
}
FN(t_eye) {
    int64_t n = num_i(A0), sh[2], i;
    Value t;
    (void)self;
    sh[0] = sh[1] = n;
    t = tensor_new(2, sh);
    for (i = 0; i < n; i++) AS_TENSOR(t)->data[i * n + i] = 1.0;
    (void)T;
    return t;
}
FN(t_rand) {
    int64_t shape[8], i;
    int nd;
    Value t;
    (void)self;
    if (shape_from_args(T, a, 0, shape, &nd) < 0) return NONEV;
    t = tensor_new(nd, shape);
    for (i = 0; i < AS_TENSOR(t)->size; i++) AS_TENSOR(t)->data[i] = rng_float(T->I);
    return t;
}
FN(t_randn) {
    int64_t shape[8], i;
    int nd;
    Value t;
    (void)self;
    if (shape_from_args(T, a, 0, shape, &nd) < 0) return NONEV;
    t = tensor_new(nd, shape);
    for (i = 0; i < AS_TENSOR(t)->size; i++) {
        double u1 = rng_float(T->I), u2 = rng_float(T->I);
        if (u1 < 1e-300) u1 = 1e-300;
        AS_TENSOR(t)->data[i] = sqrt(-2 * log(u1)) * cos(6.283185307179586 * u2);
    }
    return t;
}

/* ── tensor methods ── */
#define SELFT AS_TENSOR(self)
static Value tm_sum(Ctx *T, Value self, Args *a) {
    int64_t i;
    double s = 0;
    Value ax = argn(a, 0, "axis");
    if (ax.t == T_INT && SELFT->ndim == 2) {
        int64_t r = SELFT->shape[0], c = SELFT->shape[1], j;
        Value out = tensor_1d(ax.u.i == 0 ? c : r);
        for (i = 0; i < r; i++) for (j = 0; j < c; j++) AS_TENSOR(out)->data[ax.u.i == 0 ? j : i] += SELFT->data[i * c + j];
        return out;
    }
    (void)T;
    for (i = 0; i < SELFT->size; i++) s += SELFT->data[i];
    return v_float(s);
}
static Value tm_mean(Ctx *T, Value self, Args *a) {
    Value s = tm_sum(T, self, a);
    Value ax = argn(a, 0, "axis");
    if (s.t == T_TENSOR) {
        int64_t i, n = ax.u.i == 0 ? SELFT->shape[0] : SELFT->shape[1];
        for (i = 0; i < AS_TENSOR(s)->size; i++) AS_TENSOR(s)->data[i] /= (double)n;
        return s;
    }
    return v_float(SELFT->size ? s.u.f / (double)SELFT->size : 0.0);
}
static Value tm_var(Ctx *T, Value self, Args *a) {
    double m = tm_mean(T, self, a).u.f, s = 0;
    int64_t i;
    for (i = 0; i < SELFT->size; i++) s += (SELFT->data[i] - m) * (SELFT->data[i] - m);
    return v_float(SELFT->size ? s / (double)SELFT->size : 0.0);
}
static Value tm_std(Ctx *T, Value self, Args *a) { return v_float(sqrt(tm_var(T, self, a).u.f)); }
static Value tm_minmax(Value self, int mx, int arg) {
    int64_t i, bi = 0;
    if (!SELFT->size) return arg ? v_int(0) : v_float(0);
    for (i = 1; i < SELFT->size; i++) if (mx ? SELFT->data[i] > SELFT->data[bi] : SELFT->data[i] < SELFT->data[bi]) bi = i;
    return arg ? v_int(bi) : v_float(SELFT->data[bi]);
}
static Value tm_min(Ctx *T, Value self, Args *a) { (void)T; (void)a; return tm_minmax(self, 0, 0); }
static Value tm_max(Ctx *T, Value self, Args *a) { (void)T; (void)a; return tm_minmax(self, 1, 0); }
static Value tm_argmin(Ctx *T, Value self, Args *a) { (void)T; (void)a; return tm_minmax(self, 0, 1); }
static Value tm_argmax(Ctx *T, Value self, Args *a) { (void)T; (void)a; return tm_minmax(self, 1, 1); }
static Value tm_shape(Ctx *T, Value self, Args *a) { (void)T; (void)a; return shape_list(SELFT); }
static Value tm_ndim(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_int(SELFT->ndim); }
static Value tm_size(Ctx *T, Value self, Args *a) { (void)T; (void)a; return v_int(SELFT->size); }
static Value nested_list(Tensor *t, int d, int64_t *off) {
    Value l = list_new(t->shape[d]);
    int64_t i;
    for (i = 0; i < t->shape[d]; i++) {
        if (d == t->ndim - 1) list_push(l, v_float(t->data[(*off)++]));
        else list_push(l, nested_list(t, d + 1, off));
    }
    return l;
}
static Value tm_toList(Ctx *T, Value self, Args *a) {
    int64_t off = 0, i;
    (void)T;
    if (truthy(kwarg(a, "nested")) && SELFT->ndim > 1) return nested_list(SELFT, 0, &off);
    {
        Value l = list_new(SELFT->size);
        for (i = 0; i < SELFT->size; i++) list_push(l, v_float(SELFT->data[i]));
        return l;
    }
}
static Value tm_reshape(Ctx *T, Value self, Args *a) {
    int64_t shape[8], total = 1, infer = -1, i;
    int nd;
    Value t;
    if (shape_from_args(T, a, 0, shape, &nd) < 0) return NONEV;
    for (i = 0; i < nd; i++) { if (shape[i] == -1) infer = i; else total *= shape[i]; }
    (void)infer;
    if (total != SELFT->size) return rt_error_kind(T, "value", "cannot reshape a tensor of %lld elements", (long long)SELFT->size);
    t = tensor_new(nd, shape);
    memcpy(AS_TENSOR(t)->data, SELFT->data, sizeof(double) * (size_t)SELFT->size);
    return t;
}
static Value tm_transpose(Ctx *T, Value self, Args *a) {
    Value t;
    int64_t r, c, i, j, sh[2];
    (void)T; (void)a;
    if (SELFT->ndim != 2) { int64_t n = SELFT->size; t = tensor_new(1, &n); memcpy(AS_TENSOR(t)->data, SELFT->data, sizeof(double) * (size_t)n); return t; }
    r = SELFT->shape[0]; c = SELFT->shape[1];
    sh[0] = c; sh[1] = r;
    t = tensor_new(2, sh);
    for (i = 0; i < r; i++) for (j = 0; j < c; j++) AS_TENSOR(t)->data[j * r + i] = SELFT->data[i * c + j];
    return t;
}
static Value tm_flatten(Ctx *T, Value self, Args *a) { int64_t n = SELFT->size; Value t = tensor_new(1, &n); (void)T; (void)a; memcpy(AS_TENSOR(t)->data, SELFT->data, sizeof(double) * (size_t)n); return t; }
static Value tm_matmul(Ctx *T, Value self, Args *a) {
    Value ov = to_tensor_arg(T, A0), out;
    Tensor *x = SELFT, *y;
    int64_t m, k1, k2, n, i, j, p, sh[2];
    CHECK(T);
    y = AS_TENSOR(ov);
    if (x->ndim == 1 && y->ndim == 1) {
        double s = 0;
        if (x->size != y->size) return rt_error_kind(T, "value", "matmul: lengths differ");
        for (i = 0; i < x->size; i++) s += x->data[i] * y->data[i];
        return v_float(s);
    }
    m = x->ndim == 2 ? x->shape[0] : 1; k1 = x->ndim == 2 ? x->shape[1] : x->size;
    k2 = y->ndim == 2 ? y->shape[0] : y->size; n = y->ndim == 2 ? y->shape[1] : 1;
    if (k1 != k2) return rt_error_kind(T, "value", "matmul shape mismatch: [%lld, %lld] vs [%lld, %lld]", (long long)m, (long long)k1, (long long)k2, (long long)n);
    sh[0] = m; sh[1] = n;
    out = tensor_new(2, sh);
    for (i = 0; i < m; i++)
        for (p = 0; p < k1; p++) {
            double xv = x->data[i * k1 + p];
            for (j = 0; j < n; j++) AS_TENSOR(out)->data[i * n + j] += xv * y->data[p * n + j];
        }
    if (y->ndim == 1) { AS_TENSOR(out)->ndim = 1; AS_TENSOR(out)->shape[0] = m; }
    return out;
}
static Value tm_dot(Ctx *T, Value self, Args *a) {
    Value ov = to_tensor_arg(T, A0);
    int64_t i;
    double s = 0;
    CHECK(T);
    if (AS_TENSOR(ov)->size != SELFT->size) return rt_error_kind(T, "value", "dot product requires same-length tensors");
    for (i = 0; i < SELFT->size; i++) s += SELFT->data[i] * AS_TENSOR(ov)->data[i];
    return v_float(s);
}
#define TMAP(name, expr) static Value name(Ctx *T, Value self, Args *a) { Value t = tensor_like(SELFT); int64_t i; (void)T; (void)a; for (i = 0; i < SELFT->size; i++) { double x = SELFT->data[i]; AS_TENSOR(t)->data[i] = (expr); } return t; }
TMAP(tm_abs, fabs(x))
TMAP(tm_sqrt, sqrt(x))
TMAP(tm_exp, exp(x))
TMAP(tm_log, log(x))
TMAP(tm_tanh, tanh(x))
TMAP(tm_relu, x > 0 ? x : 0)
TMAP(tm_sigmoid, 1.0 / (1.0 + exp(-x)))
TMAP(tm_square, x * x)
static Value tm_softmax(Ctx *T, Value self, Args *a) {
    Value t = tensor_like(SELFT);
    int64_t i;
    double mx = -HUGE_VAL, s = 0;
    (void)T; (void)a;
    for (i = 0; i < SELFT->size; i++) if (SELFT->data[i] > mx) mx = SELFT->data[i];
    for (i = 0; i < SELFT->size; i++) { AS_TENSOR(t)->data[i] = exp(SELFT->data[i] - mx); s += AS_TENSOR(t)->data[i]; }
    for (i = 0; i < SELFT->size; i++) AS_TENSOR(t)->data[i] /= s;
    return t;
}
static Value tm_clip(Ctx *T, Value self, Args *a) {
    double lo = arg_float(T, a, 0, "min", -HUGE_VAL), hi = arg_float(T, a, 1, "max", HUGE_VAL);
    Value t = tensor_like(SELFT);
    int64_t i;
    for (i = 0; i < SELFT->size; i++) { double x = SELFT->data[i]; AS_TENSOR(t)->data[i] = x < lo ? lo : x > hi ? hi : x; }
    return t;
}
static Value tm_norm(Ctx *T, Value self, Args *a) { double s = 0; int64_t i; (void)T; (void)a; for (i = 0; i < SELFT->size; i++) s += SELFT->data[i] * SELFT->data[i]; return v_float(sqrt(s)); }
static Value tm_map(Ctx *T, Value self, Args *a) {
    Value t = tensor_like(SELFT), fn = A0;
    int64_t i;
    for (i = 0; i < SELFT->size; i++) { Value r = call1(T, fn, v_float(SELFT->data[i])); CHECK(T); AS_TENSOR(t)->data[i] = num_f(r); }
    return t;
}
static Value tm_item(Ctx *T, Value self, Args *a) {
    int64_t i = arg_int(T, a, 0, "index", 0);
    if (i < 0) i += SELFT->size;
    if (i < 0 || i >= SELFT->size) return rt_error_kind(T, "index", "tensor index %lld out of range", (long long)i);
    return v_float(SELFT->data[i]);
}
static Value tm_slice(Ctx *T, Value self, Args *a) {
    int64_t s = arg_int(T, a, 0, "start", 0), e = arg_present(a, 1, "end") ? arg_int(T, a, 1, "end", SELFT->size) : SELFT->size, n;
    Value t;
    if (s < 0) s += SELFT->size;
    if (e < 0) e += SELFT->size;
    if (s < 0) s = 0;
    if (e > SELFT->size) e = SELFT->size;
    n = e > s ? e - s : 0;
    t = tensor_1d(n);
    if (n) memcpy(AS_TENSOR(t)->data, SELFT->data + s, sizeof(double) * (size_t)n);
    return t;
}
static Value tm_copy(Ctx *T, Value self, Args *a) { Value t = tensor_like(SELFT); (void)T; (void)a; memcpy(AS_TENSOR(t)->data, SELFT->data, sizeof(double) * (size_t)SELFT->size); return t; }

typedef struct TEnt { const char *n; BuiltinFn f; int prop; } TEnt;
static const TEnt TENSOR_M[] = {
    {"sum", tm_sum, 0}, {"mean", tm_mean, 0}, {"var", tm_var, 0}, {"std", tm_std, 0}, {"min", tm_min, 0}, {"max", tm_max, 0},
    {"argmin", tm_argmin, 0}, {"argmax", tm_argmax, 0}, {"shape", tm_shape, 0}, {"ndim", tm_ndim, 1}, {"size", tm_size, 1},
    {"len", tm_size, 1}, {"toList", tm_toList, 0}, {"tolist", tm_toList, 0}, {"data", tm_toList, 1}, {"reshape", tm_reshape, 0},
    {"transpose", tm_transpose, 0}, {"T", tm_transpose, 1}, {"flatten", tm_flatten, 0}, {"matmul", tm_matmul, 0},
    {"dot", tm_dot, 0}, {"abs", tm_abs, 0}, {"sqrt", tm_sqrt, 0}, {"exp", tm_exp, 0}, {"log", tm_log, 0},
    {"tanh", tm_tanh, 0}, {"relu", tm_relu, 0}, {"sigmoid", tm_sigmoid, 0}, {"square", tm_square, 0},
    {"softmax", tm_softmax, 0}, {"clip", tm_clip, 0}, {"norm", tm_norm, 0}, {"map", tm_map, 0}, {"apply", tm_map, 0},
    {"item", tm_item, 0}, {"slice", tm_slice, 0}, {"copy", tm_copy, 0}, {NULL, NULL, 0}
};

/* ── autodiff ── */
static Value dual_val_fn(Ctx *T, Value v, double (*f)(double), double (*df)(double), const char *name) {
    if (v.t == T_DUAL) return dual_new(f(AS_DUAL(v)->val), df(AS_DUAL(v)->val) * AS_DUAL(v)->deriv);
    if (IS_NUM(v)) return v_float(f(num_f(v)));
    return rt_error_kind(T, "type", "ad.%s expects a number or dual", name);
}
static double d_sin(double x) { return cos(x); }
static double d_cos(double x) { return -sin(x); }
static double d_exp(double x) { return exp(x); }
static double d_log(double x) { return 1.0 / x; }
static double d_sqrt(double x) { return 0.5 / sqrt(x); }
static double d_tanh(double x) { double t = tanh(x); return 1 - t * t; }
static double f_sig(double x) { return 1.0 / (1.0 + exp(-x)); }
static double d_sig(double x) { double s = f_sig(x); return s * (1 - s); }
FN(ad_sin) { (void)self; return dual_val_fn(T, A0, sin, d_sin, "sin"); }
FN(ad_cos) { (void)self; return dual_val_fn(T, A0, cos, d_cos, "cos"); }
FN(ad_exp) { (void)self; return dual_val_fn(T, A0, exp, d_exp, "exp"); }
FN(ad_log) { (void)self; return dual_val_fn(T, A0, log, d_log, "log"); }
FN(ad_sqrt) { (void)self; return dual_val_fn(T, A0, sqrt, d_sqrt, "sqrt"); }
FN(ad_tanh) { (void)self; return dual_val_fn(T, A0, tanh, d_tanh, "tanh"); }
FN(ad_sigmoid) { (void)self; return dual_val_fn(T, A0, f_sig, d_sig, "sigmoid"); }
FN(ad_pow) { (void)self; return dual_op(T, TK_STARSTAR, A0, A1); }
FN(ad_dual) { (void)self; (void)T; return dual_new(num_f(A0), arg_float(T, a, 1, "deriv", 0)); }
FN(ad_value) { (void)self; (void)T; return v_float(num_f(A0)); }
FN(ad_deriv) { (void)self; (void)T; return v_float(A0.t == T_DUAL ? AS_DUAL(A0)->deriv : 0.0); }
FN(ad_grad) {
    Value r = call1(T, A0, dual_new(num_f(A1), 1.0));
    (void)self;
    CHECK(T);
    return v_float(r.t == T_DUAL ? AS_DUAL(r)->deriv : 0.0);
}
FN(ad_gradient) {
    /* numeric-exact gradient of f(list) via one dual pass per coordinate */
    Value xs = want_list(T, A1, "ad.gradient"), out;
    int64_t i, n;
    (void)self;
    CHECK(T);
    n = AS_LIST(xs)->len;
    out = list_new(n);
    for (i = 0; i < n; i++) {
        Value args = list_new(n), r;
        int64_t k;
        for (k = 0; k < n; k++) list_push(args, dual_new(num_f(AS_LIST(xs)->items[k]), k == i ? 1.0 : 0.0));
        r = call1(T, A0, args);
        CHECK(T);
        list_push(out, v_float(r.t == T_DUAL ? AS_DUAL(r)->deriv : 0.0));
    }
    return out;
}

Value tensor_method(Ctx *T, Value obj, Sym *name, Args *a, int *found) {
    int i;
    *found = 0;
    if (obj.t == T_DUAL) {
        if (!strcmp(name->name, "value") || !strcmp(name->name, "val")) { *found = 1; return v_float(AS_DUAL(obj)->val); }
        if (!strcmp(name->name, "deriv")) { *found = 1; return v_float(AS_DUAL(obj)->deriv); }
        return NONEV;
    }
    for (i = 0; TENSOR_M[i].n; i++) {
        if (!strcmp(TENSOR_M[i].n, name->name)) {
            *found = 1;
            if (a->argc == -1) {
                if (TENSOR_M[i].prop) { Args z; memset(&z, 0, sizeof z); return TENSOR_M[i].f(T, obj, &z); }
                return mk_builtin_sym(name, TENSOR_M[i].f, obj);
            }
            return TENSOR_M[i].f(T, obj, a);
        }
    }
    return NONEV;
}

/* ═══════════════════════════ pipeline ═════════════════════════════════ */
static Value pipe_getattr(Ctx *T, Value self, Sym *name, int *found);
static void pipe_tostr(Ctx *T, Value self, SB *sb) { (void)T; sb_printf(sb, "<Pipeline %lld steps>", (long long)AS_LIST(AS_NATIVE(self)->extra)->len); }
static const NativeType PIPE_T = { "Pipeline", pipe_getattr, NULL, pipe_tostr };
static Value pipe_new(Value src, Value steps) {
    Value p = native_new(&PIPE_T, NULL);
    AS_NATIVE(p)->data = src;
    AS_NATIVE(p)->extra = steps;
    return p;
}
static Value pipe_add(Value self, const char *kind, Value arg) {
    Value steps = list_from(AS_LIST(AS_NATIVE(self)->extra)->items, AS_LIST(AS_NATIVE(self)->extra)->len), st = list_new(2);
    list_push(st, str_c(kind));
    list_push(st, arg);
    list_push(steps, st);
    return pipe_new(AS_NATIVE(self)->data, steps);
}
static Value pipe_exec(Ctx *T, Value self) {
    Value data = iter_to_list(T, AS_NATIVE(self)->data), steps = AS_NATIVE(self)->extra;
    int64_t s, i;
    CHECK(T);
    data = list_from(AS_LIST(data)->items, AS_LIST(data)->len);
    for (s = 0; s < AS_LIST(steps)->len; s++) {
        Value st = AS_LIST(steps)->items[s];
        const char *k = cstr(AS_LIST(st)->items[0]);
        Value arg = AS_LIST(st)->items[1], out = list_new(AS_LIST(data)->len);
        if (!strcmp(k, "map")) { for (i = 0; i < AS_LIST(data)->len; i++) { Value r = call1(T, arg, AS_LIST(data)->items[i]); CHECK(T); list_push(out, r); } }
        else if (!strcmp(k, "filter")) { for (i = 0; i < AS_LIST(data)->len; i++) { Value r = call1(T, arg, AS_LIST(data)->items[i]); CHECK(T); if (truthy(r)) list_push(out, AS_LIST(data)->items[i]); } }
        else if (!strcmp(k, "batch")) {
            int64_t n = num_i(arg) > 0 ? num_i(arg) : 1;
            Value cur = v_none();
            for (i = 0; i < AS_LIST(data)->len; i++) { if (i % n == 0) { cur = list_new(n); list_push(out, cur); } list_push(cur, AS_LIST(data)->items[i]); }
        } else if (!strcmp(k, "flatten")) {
            for (i = 0; i < AS_LIST(data)->len; i++) {
                Value x = AS_LIST(data)->items[i];
                if (x.t == T_LIST) { int64_t j; for (j = 0; j < AS_LIST(x)->len; j++) list_push(out, AS_LIST(x)->items[j]); }
                else list_push(out, x);
            }
        } else if (!strcmp(k, "take")) { int64_t n = num_i(arg); for (i = 0; i < AS_LIST(data)->len && i < n; i++) list_push(out, AS_LIST(data)->items[i]); }
        else if (!strcmp(k, "skip")) { int64_t n = num_i(arg); for (i = n; i < AS_LIST(data)->len; i++) list_push(out, AS_LIST(data)->items[i]); }
        else if (!strcmp(k, "shuffle")) {
            out = data;
            for (i = AS_LIST(out)->len - 1; i > 0; i--) {
                int64_t j = (int64_t)(rng_next(T->I) % (uint64_t)(i + 1));
                Value t = AS_LIST(out)->items[i]; AS_LIST(out)->items[i] = AS_LIST(out)->items[j]; AS_LIST(out)->items[j] = t;
            }
        } else if (!strcmp(k, "zip")) {
            Value other = arg.t == T_NATIVE && AS_NATIVE(arg)->type == &PIPE_T ? pipe_exec(T, arg) : iter_to_list(T, arg);
            CHECK(T);
            for (i = 0; i < AS_LIST(data)->len && i < AS_LIST(other)->len; i++) { Value pr[2]; pr[0] = AS_LIST(data)->items[i]; pr[1] = AS_LIST(other)->items[i]; list_push(out, tuple_from(pr, 2)); }
        } else if (!strcmp(k, "unique")) {
            Value seen = map_new();
            for (i = 0; i < AS_LIST(data)->len; i++) { Value x = AS_LIST(data)->items[i]; if (map_get(NULL, seen, x, NULL)) continue; map_set(T, seen, x, v_bool(1)); if (T->sig) { T->sig = SIG_NONE; } list_push(out, x); }
        }
        data = out;
    }
    return data;
}
FN(pp_map) { (void)T; return pipe_add(self, "map", A0); }
FN(pp_filter) { (void)T; return pipe_add(self, "filter", A0); }
FN(pp_batch) { (void)T; return pipe_add(self, "batch", A0); }
FN(pp_flatten) { (void)T; (void)a; return pipe_add(self, "flatten", v_none()); }
FN(pp_take) { (void)T; return pipe_add(self, "take", A0); }
FN(pp_skip) { (void)T; return pipe_add(self, "skip", A0); }
FN(pp_shuffle) { (void)T; (void)a; return pipe_add(self, "shuffle", v_none()); }
FN(pp_zip) { (void)T; return pipe_add(self, "zip", A0); }
FN(pp_unique) { (void)T; (void)a; return pipe_add(self, "unique", v_none()); }
FN(pp_collect) { (void)a; return pipe_exec(T, self); }
FN(pp_count) { Value d = pipe_exec(T, self); (void)a; CHECK(T); return v_int(AS_LIST(d)->len); }
FN(pp_forEach) { Value d = pipe_exec(T, self); int64_t i; CHECK(T); for (i = 0; i < AS_LIST(d)->len; i++) { call1(T, A0, AS_LIST(d)->items[i]); CHECK(T); } return NONEV; }
FN(pp_reduce) {
    Value d = pipe_exec(T, self), acc;
    int64_t i = 0;
    CHECK(T);
    if (arg_present(a, 1, "init")) acc = argn(a, 1, "init");
    else { if (!AS_LIST(d)->len) return NONEV; acc = AS_LIST(d)->items[0]; i = 1; }
    for (; i < AS_LIST(d)->len; i++) { acc = call2(T, A0, acc, AS_LIST(d)->items[i]); CHECK(T); }
    return acc;
}
static Value pipe_getattr(Ctx *T, Value self, Sym *name, int *found) {
    static const struct { const char *n; BuiltinFn f; } tab[] = {
        {"map", pp_map}, {"filter", pp_filter}, {"batch", pp_batch}, {"flatten", pp_flatten}, {"take", pp_take},
        {"skip", pp_skip}, {"shuffle", pp_shuffle}, {"zip", pp_zip}, {"unique", pp_unique}, {"collect", pp_collect},
        {"toList", pp_collect}, {"count", pp_count}, {"forEach", pp_forEach}, {"reduce", pp_reduce}, {NULL, NULL}
    };
    int i;
    (void)T;
    for (i = 0; tab[i].n; i++) if (!strcmp(tab[i].n, name->name)) { *found = 1; return mk_builtin_sym(name, tab[i].f, self); }
    *found = 0;
    return NONEV;
}
FN(pl_from) { (void)T; (void)self; return pipe_new(A0, list_new(0)); }
Value pipeline_iter_list(Ctx *T, Value v, int *handled) {
    *handled = 0;
    if (v.t == T_NATIVE && AS_NATIVE(v)->type == &PIPE_T) { *handled = 1; return pipe_exec(T, v); }
    return NONEV;
}

/* ═══════════════════════════ model files ══════════════════════════════ */
static void put_u32(SB *b, uint32_t v) { int i; for (i = 0; i < 4; i++) sb_putc(b, (char)((v >> (8 * i)) & 0xFF)); }
static void put_u64(SB *b, uint64_t v) { int i; for (i = 0; i < 8; i++) sb_putc(b, (char)((v >> (8 * i)) & 0xFF)); }
static void put_f64(SB *b, double d) { uint64_t u; memcpy(&u, &d, 8); put_u64(b, u); }
FN(md_save) {
    Value m = A0, k, v, meta = map_new();
    const char *path = arg_str(T, a, 1, "path", NULL);
    int64_t pos = 0, cnt = 0, i;
    SB b, body;
    (void)self;
    CHECK(T);
    if (m.t != T_MAP || !path) return rt_error_kind(T, "type", "model.save(weights: map, path: str)");
    if (policy_path(T, path, 1) < 0) return NONEV;
    sb_init(&b); sb_init(&body);
    while (map_iter(m, &pos, &k, &v)) {
        if (str_eq_c(k, "__meta__")) { meta = v; continue; }
        if (v.t != T_TENSOR) continue;
        {
            Value ks = to_str(T, k);
            Tensor *t = AS_TENSOR(v);
            int d;
            put_u32(&body, (uint32_t)AS_STR(ks)->len);
            sb_put(&body, AS_STR(ks)->data, (size_t)AS_STR(ks)->len);
            sb_putc(&body, (char)t->ndim);
            for (d = 0; d < t->ndim; d++) put_u64(&body, (uint64_t)t->shape[d]);
            for (i = 0; i < t->size; i++) put_f64(&body, t->data[i]);
            cnt++;
        }
    }
    sb_put(&b, "WKTM", 4);
    sb_putc(&b, 1);
    put_u32(&b, (uint32_t)cnt);
    sb_put(&b, body.buf ? body.buf : "", body.len);
    {
        SB js;
        sb_init(&js);
        json_write(T, meta.t == T_MAP ? meta : map_new(), &js, 0, 0, 0);
        put_u32(&b, (uint32_t)js.len);
        sb_put(&b, js.buf ? js.buf : "", js.len);
        sb_free(&js);
    }
    if (plat_write_file(path, b.buf, b.len, 0) < 0) { sb_free(&b); sb_free(&body); return rt_error_kind(T, "io", "cannot write model file '%s'", path); }
    sb_free(&b); sb_free(&body);
    return NONEV;
}
static uint32_t rd_u32(const unsigned char *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t rd_u64(const unsigned char *p) { return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32); }
FN(md_load) {
    const char *path = arg_str(T, a, 0, "path", NULL);
    size_t n, off = 0;
    unsigned char *s;
    uint32_t cnt, i;
    Value out;
    (void)self;
    CHECK(T);
    if (!path) return rt_error_kind(T, "type", "model.load(path)");
    s = (unsigned char *)read_text_file(T, path, &n);
    if (!s) return NONEV;
#define NEED_B(k) do { if (off + (k) > n) { free(s); return rt_error_kind(T, "value", "truncated WKTM file '%s'", path); } } while (0)
    NEED_B(9);
    if (memcmp(s, "WKTM", 4)) { free(s); return rt_error_kind(T, "value", "'%s' is not a WKTM model file", path); }
    off = 5;
    cnt = rd_u32(s + off); off += 4;
    out = map_new();
    for (i = 0; i < cnt; i++) {
        uint32_t nl;
        int nd, d;
        int64_t sh[8];
        Value name, t;
        int64_t k;
        NEED_B(4);
        nl = rd_u32(s + off); off += 4;
        NEED_B(nl + 1);
        name = str_new((char *)s + off, nl); off += nl;
        nd = s[off++];
        if (nd > 8) { free(s); return rt_error_kind(T, "value", "bad tensor rank in '%s'", path); }
        NEED_B((size_t)nd * 8);
        for (d = 0; d < nd; d++) { sh[d] = (int64_t)rd_u64(s + off); off += 8; }
        t = tensor_new(nd, sh);
        NEED_B((size_t)AS_TENSOR(t)->size * 8);
        for (k = 0; k < AS_TENSOR(t)->size; k++) { uint64_t u = rd_u64(s + off); memcpy(&AS_TENSOR(t)->data[k], &u, 8); off += 8; }
        map_set(T, out, name, t);
    }
    if (off + 4 <= n) {
        uint32_t ml = rd_u32(s + off);
        off += 4;
        if (ml > 0 && off + ml <= n) { Value meta = json_parse(T, (char *)s + off, ml); if (T->sig) { T->sig = SIG_NONE; meta = map_new(); } map_set_c(out, "__meta__", meta); }
        else map_set_c(out, "__meta__", map_new());
    }
#undef NEED_B
    free(s);
    return out;
}
FN(md_meta) {
    Value m = A0, meta;
    (void)self; (void)T;
    if (m.t != T_MAP) return NONEV;
    meta = map_get_c(m, "__meta__");
    if (meta.t != T_MAP) meta = map_new();
    if (a->argc > 1) { Value out = v_none(); map_get(NULL, meta, to_str(T, A1), &out); return out; }
    return meta;
}
FN(md_setMeta) {
    Value m = A0, meta;
    (void)self;
    if (m.t != T_MAP) return rt_error_kind(T, "type", "model.setMeta expects a weights map");
    meta = map_get_c(m, "__meta__");
    if (meta.t != T_MAP) { meta = map_new(); map_set_c(m, "__meta__", meta); }
    map_set(T, meta, to_str(T, A1), A2);
    return NONEV;
}
static float half_to_float(uint16_t h) {
    uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 0x1F, m = h & 0x3FF, f;
    float out;
    if (e == 0) { if (!m) f = s; else { float r = (float)m / 1024.0f / 16384.0f; return s ? -r : r; } }
    else if (e == 31) f = s | 0x7F800000 | (m << 13);
    else f = s | ((e + 112) << 23) | (m << 13);
    memcpy(&out, &f, 4);
    return out;
}
static int gguf_skip(const unsigned char *s, size_t n, size_t *off, uint32_t ty, int depth) {
    static const int sizes[] = { 1, 1, 2, 2, 4, 4, 4, 1, 0, 0, 8, 8, 8 };
    if (depth > 4) return -1;
    if (ty <= 12 && sizes[ty]) { *off += (size_t)sizes[ty]; return *off <= n ? 0 : -1; }
    if (ty == 8) { uint64_t l; if (*off + 8 > n) return -1; l = rd_u64(s + *off); *off += 8 + (size_t)l; return *off <= n ? 0 : -1; }
    if (ty == 9) {
        uint32_t at;
        uint64_t al, i;
        if (*off + 12 > n) return -1;
        at = rd_u32(s + *off); al = rd_u64(s + *off + 4); *off += 12;
        for (i = 0; i < al; i++) if (gguf_skip(s, n, off, at, depth + 1) < 0) return -1;
        return 0;
    }
    return -1;
}
FN(md_loadGGUF) {
    const char *path = arg_str(T, a, 0, "path", NULL);
    size_t n, off;
    unsigned char *s;
    uint64_t nt, nkv, i;
    Value out, infos = list_new(16), meta = map_new();
    (void)self;
    CHECK(T);
    if (!path) return rt_error_kind(T, "type", "model.loadGGUF(path)");
    s = (unsigned char *)read_text_file(T, path, &n);
    if (!s) return NONEV;
    if (n < 24 || memcmp(s, "GGUF", 4)) { free(s); return rt_error_kind(T, "value", "'%s' is not a GGUF file", path); }
    nt = rd_u64(s + 8); nkv = rd_u64(s + 16); off = 24;
    for (i = 0; i < nkv; i++) {
        uint64_t kl;
        uint32_t ty;
        Value key;
        if (off + 8 > n) goto bad;
        kl = rd_u64(s + off); off += 8;
        if (off + kl + 4 > n) goto bad;
        key = str_new((char *)s + off, (size_t)kl); off += (size_t)kl;
        ty = rd_u32(s + off); off += 4;
        if (ty == 8 && off + 8 <= n) {
            uint64_t sl = rd_u64(s + off);
            if (off + 8 + sl <= n) map_set(T, meta, key, str_new((char *)s + off + 8, (size_t)sl));
        } else if (ty == 4 && off + 4 <= n) map_set(T, meta, key, v_int(rd_u32(s + off)));
        if (gguf_skip(s, n, &off, ty, 0) < 0) goto bad;
    }
    for (i = 0; i < nt; i++) {
        uint64_t nl, toff;
        uint32_t nd, d, dt;
        Value info = list_new(4), shp = list_new(4);
        if (off + 8 > n) goto bad;
        nl = rd_u64(s + off); off += 8;
        if (off + nl + 4 > n) goto bad;
        list_push(info, str_new((char *)s + off, (size_t)nl)); off += (size_t)nl;
        nd = rd_u32(s + off); off += 4;
        if (nd > 8 || off + nd * 8 + 12 > n) goto bad;
        for (d = 0; d < nd; d++) { list_push(shp, v_int((int64_t)rd_u64(s + off))); off += 8; }
        dt = rd_u32(s + off); off += 4;
        toff = rd_u64(s + off); off += 8;
        list_push(info, shp); list_push(info, v_int(dt)); list_push(info, v_int((int64_t)toff));
        list_push(infos, info);
    }
    {
        size_t align = 32, data_start = (off + align - 1) / align * align;
        out = map_new();
        for (i = 0; i < (uint64_t)AS_LIST(infos)->len; i++) {
            Value info = AS_LIST(infos)->items[i], shp = AS_LIST(info)->items[1], t;
            int64_t sh[8], k, total;
            int nd = (int)AS_LIST(shp)->len, d;
            int dt = (int)AS_LIST(info)->items[2].u.i;
            size_t p = data_start + (size_t)AS_LIST(info)->items[3].u.i;
            for (d = 0; d < nd; d++) sh[nd - 1 - d] = AS_LIST(shp)->items[d].u.i;   /* GGUF lists dims innermost-first */
            t = tensor_new(nd ? nd : 1, nd ? sh : (int64_t[]){1});
            total = AS_TENSOR(t)->size;
            if (dt == 0 && p + (size_t)total * 4 <= n) { for (k = 0; k < total; k++) { uint32_t u = rd_u32(s + p + (size_t)k * 4); float f; memcpy(&f, &u, 4); AS_TENSOR(t)->data[k] = f; } }
            else if (dt == 1 && p + (size_t)total * 2 <= n) { for (k = 0; k < total; k++) AS_TENSOR(t)->data[k] = half_to_float((uint16_t)(s[p + (size_t)k * 2] | (s[p + (size_t)k * 2 + 1] << 8))); }
            map_set(T, out, AS_LIST(info)->items[0], t);
        }
        map_set_c(out, "__meta__", meta);
    }
    free(s);
    return out;
bad:
    free(s);
    return rt_error_kind(T, "value", "malformed GGUF file '%s'", path);
}
FN(md_loadONNX) {
    (void)self; (void)a;
    return rt_error_kind(T, "io", "model.loadONNX: ONNX inference is not built into this pure-C build; export weights to GGUF or WKTM, or use `import python \"onnxruntime\"`");
}

/* ═══════════════════════════ classic ML ═══════════════════════════════ */
static int to_matrix(Ctx *T, Value X, double **out, int64_t *rows, int64_t *cols) {
    Value l;
    int64_t i, j;
    if (X.t == T_TENSOR) {
        Tensor *t = AS_TENSOR(X);
        *rows = t->ndim == 2 ? t->shape[0] : t->size;
        *cols = t->ndim == 2 ? t->shape[1] : 1;
        *out = (double *)gc_alloc(sizeof(double) * (size_t)(t->size + 1), GC_ATOMIC);
        memcpy(*out, t->data, sizeof(double) * (size_t)t->size);
        return 0;
    }
    l = want_list(T, X, "ml");
    if (T->sig) return -1;
    *rows = AS_LIST(l)->len;
    *cols = 1;
    if (*rows && (AS_LIST(l)->items[0].t == T_LIST || AS_LIST(l)->items[0].t == T_TUPLE)) {
        Value r0 = iter_to_list(T, AS_LIST(l)->items[0]);
        *cols = AS_LIST(r0)->len;
    }
    *out = (double *)gc_alloc(sizeof(double) * (size_t)(*rows * *cols + 1), GC_ATOMIC);
    for (i = 0; i < *rows; i++) {
        Value r = AS_LIST(l)->items[i];
        if (r.t == T_LIST || r.t == T_TUPLE) {
            Value rl = iter_to_list(T, r);
            if (AS_LIST(rl)->len != *cols) { rt_error_kind(T, "value", "ml: row %lld has %lld features, expected %lld", (long long)i, (long long)AS_LIST(rl)->len, (long long)*cols); return -1; }
            for (j = 0; j < *cols; j++) (*out)[i * *cols + j] = num_f(AS_LIST(rl)->items[j]);
        } else (*out)[i * *cols] = num_f(r);
    }
    return 0;
}
static Value vec_list(const double *v, int64_t n) { Value l = list_new(n); int64_t i; for (i = 0; i < n; i++) list_push(l, v_float(v[i])); return l; }

/* solve (A) x = b in place, n x n, Gaussian elimination with partial pivoting */
static int solve(double *A, double *b, int64_t n) {
    int64_t i, j, k;
    for (i = 0; i < n; i++) {
        int64_t p = i;
        for (k = i + 1; k < n; k++) if (fabs(A[k * n + i]) > fabs(A[p * n + i])) p = k;
        if (fabs(A[p * n + i]) < 1e-12) A[p * n + i] += 1e-9;
        if (p != i) { for (j = 0; j < n; j++) { double t = A[i * n + j]; A[i * n + j] = A[p * n + j]; A[p * n + j] = t; } { double t = b[i]; b[i] = b[p]; b[p] = t; } }
        for (k = i + 1; k < n; k++) {
            double f = A[k * n + i] / A[i * n + i];
            for (j = i; j < n; j++) A[k * n + j] -= f * A[i * n + j];
            b[k] -= f * b[i];
        }
    }
    for (i = n - 1; i >= 0; i--) {
        double s = b[i];
        for (j = i + 1; j < n; j++) s -= A[i * n + j] * b[j];
        b[i] = s / A[i * n + i];
    }
    return 0;
}

static Value ml_getattr(Ctx *T, Value self, Sym *name, int *found);
static void ml_tostr(Ctx *T, Value self, SB *sb) { (void)T; sb_printf(sb, "<%s>", cstr(map_get_c(AS_NATIVE(self)->data, "kind"))); }
static const NativeType MLM_T = { "Model", ml_getattr, NULL, ml_tostr };
static Value mlm_new(const char *kind) { Value v = native_new(&MLM_T, NULL), d = map_new(); map_set_c(d, "kind", str_c(kind)); AS_NATIVE(v)->data = d; return v; }
#define MD (AS_NATIVE(self)->data)

static Value lr_fit(Ctx *T, Value self, Args *a) {
    double *X, *y, *A, *b;
    int64_t n, p, ny, c2, i, j, k, d;
    if (to_matrix(T, A0, &X, &n, &p) < 0) return NONEV;
    if (to_matrix(T, A1, &y, &ny, &c2) < 0) return NONEV;
    if (ny != n) return rt_error_kind(T, "value", "ml: X has %lld rows but y has %lld", (long long)n, (long long)ny);
    d = p + 1;
    A = (double *)gc_alloc(sizeof(double) * (size_t)(d * d), GC_ATOMIC);
    b = (double *)gc_alloc(sizeof(double) * (size_t)d, GC_ATOMIC);
    for (i = 0; i < n; i++) {
        for (j = 0; j < d; j++) {
            double xj = j < p ? X[i * p + j] : 1.0;
            b[j] += xj * y[i];
            for (k = 0; k < d; k++) A[j * d + k] += xj * (k < p ? X[i * p + k] : 1.0);
        }
    }
    for (j = 0; j < p; j++) A[j * d + j] += num_f(map_get_c(MD, "alpha"));
    solve(A, b, d);
    map_set_c(MD, "coef", vec_list(b, p));
    map_set_c(MD, "intercept", v_float(b[p]));
    return self;
}
static double lin_pred(Value self, const double *x, int64_t p) {
    Value coef = map_get_c(MD, "coef");
    double s = num_f(map_get_c(MD, "intercept"));
    int64_t j;
    for (j = 0; j < p && j < AS_LIST(coef)->len; j++) s += num_f(AS_LIST(coef)->items[j]) * x[j];
    return s;
}
static Value lr_predict(Ctx *T, Value self, Args *a) {
    double *X;
    int64_t n, p, i;
    Value out;
    if (map_get_c(MD, "coef").t == T_NONE) return rt_error_kind(T, "value", "model is not fitted yet; call fit(X, y) first");
    if (to_matrix(T, A0, &X, &n, &p) < 0) return NONEV;
    out = list_new(n);
    for (i = 0; i < n; i++) list_push(out, v_float(lin_pred(self, X + i * p, p)));
    return out;
}
static Value lr_r2(Ctx *T, Value self, Args *a) {
    double *X, *y, m = 0, sst = 0, sse = 0;
    int64_t n, p, ny, c2, i;
    if (to_matrix(T, A0, &X, &n, &p) < 0 || to_matrix(T, A1, &y, &ny, &c2) < 0) return NONEV;
    for (i = 0; i < ny; i++) m += y[i];
    m /= (double)(ny ? ny : 1);
    for (i = 0; i < n && i < ny; i++) { double e = y[i] - lin_pred(self, X + i * p, p); sse += e * e; sst += (y[i] - m) * (y[i] - m); }
    return v_float(sst > 0 ? 1 - sse / sst : 0.0);
}
static Value lr_coef(Ctx *T, Value self, Args *a) { (void)T; (void)a; return map_get_c(MD, "coef"); }
static Value lr_intercept(Ctx *T, Value self, Args *a) { (void)T; (void)a; return map_get_c(MD, "intercept"); }

static double sigm(double z) { return 1.0 / (1.0 + exp(-z)); }
static Value lg_fit(Ctx *T, Value self, Args *a) {
    double *X, *y, *w, *mu, *sd;
    int64_t n, p, ny, c2, i, j, it;
    double lr = num_f(map_get_c(MD, "lr")), b = 0;
    int64_t iters = num_i(map_get_c(MD, "iters"));
    if (to_matrix(T, A0, &X, &n, &p) < 0 || to_matrix(T, A1, &y, &ny, &c2) < 0) return NONEV;
    if (ny != n) return rt_error_kind(T, "value", "ml: X and y lengths differ");
    w = (double *)gc_alloc(sizeof(double) * (size_t)(p + 1), GC_ATOMIC);
    mu = (double *)gc_alloc(sizeof(double) * (size_t)(p + 1), GC_ATOMIC);
    sd = (double *)gc_alloc(sizeof(double) * (size_t)(p + 1), GC_ATOMIC);
    /* standardise features for stable gradient descent */
    for (j = 0; j < p; j++) {
        double m = 0, v = 0;
        for (i = 0; i < n; i++) m += X[i * p + j];
        m /= (double)n;
        for (i = 0; i < n; i++) v += (X[i * p + j] - m) * (X[i * p + j] - m);
        mu[j] = m;
        sd[j] = sqrt(v / (double)n) > 1e-12 ? sqrt(v / (double)n) : 1.0;
    }
    for (it = 0; it < iters; it++) {
        double gb = 0;
        double *g = (double *)calloc((size_t)p + 1, sizeof(double));
        for (i = 0; i < n; i++) {
            double z = b, e;
            for (j = 0; j < p; j++) z += w[j] * (X[i * p + j] - mu[j]) / sd[j];
            e = sigm(z) - (y[i] > 0.5 ? 1.0 : 0.0);
            for (j = 0; j < p; j++) g[j] += e * (X[i * p + j] - mu[j]) / sd[j];
            gb += e;
        }
        for (j = 0; j < p; j++) w[j] -= lr * (g[j] / (double)n + 1e-4 * w[j]);
        b -= lr * gb / (double)n;
        free(g);
        if ((it & 63) == 0) { interp_tick(T); CHECK(T); }
    }
    map_set_c(MD, "w", vec_list(w, p));
    map_set_c(MD, "mu", vec_list(mu, p));
    map_set_c(MD, "sd", vec_list(sd, p));
    map_set_c(MD, "b", v_float(b));
    return self;
}
static double lg_prob(Value self, const double *x, int64_t p) {
    Value w = map_get_c(MD, "w"), mu = map_get_c(MD, "mu"), sd = map_get_c(MD, "sd");
    double z = num_f(map_get_c(MD, "b"));
    int64_t j;
    for (j = 0; j < p && j < AS_LIST(w)->len; j++) z += num_f(AS_LIST(w)->items[j]) * (x[j] - num_f(AS_LIST(mu)->items[j])) / num_f(AS_LIST(sd)->items[j]);
    return sigm(z);
}
static Value lg_predict(Ctx *T, Value self, Args *a) {
    double *X;
    int64_t n, p, i;
    Value out;
    if (map_get_c(MD, "w").t == T_NONE) return rt_error_kind(T, "value", "model is not fitted yet; call fit(X, y) first");
    if (to_matrix(T, A0, &X, &n, &p) < 0) return NONEV;
    out = list_new(n);
    for (i = 0; i < n; i++) list_push(out, v_int(lg_prob(self, X + i * p, p) >= 0.5));
    return out;
}
static Value lg_proba(Ctx *T, Value self, Args *a) {
    double *X;
    int64_t n, p, i;
    Value out;
    if (to_matrix(T, A0, &X, &n, &p) < 0) return NONEV;
    out = list_new(n);
    for (i = 0; i < n; i++) { double pr = lg_prob(self, X + i * p, p), r[2]; r[0] = 1 - pr; r[1] = pr; list_push(out, vec_list(r, 2)); }
    return out;
}
static Value lg_score(Ctx *T, Value self, Args *a) {
    double *X, *y;
    int64_t n, p, ny, c2, i, ok = 0;
    if (to_matrix(T, A0, &X, &n, &p) < 0 || to_matrix(T, A1, &y, &ny, &c2) < 0) return NONEV;
    for (i = 0; i < n && i < ny; i++) if ((lg_prob(self, X + i * p, p) >= 0.5) == (y[i] > 0.5)) ok++;
    return v_float(n ? (double)ok / (double)n : 0.0);
}

static Value km_fit(Ctx *T, Value self, Args *a) {
    double *X, *best_c = NULL, best_inertia = HUGE_VAL;
    int64_t n, p, k = num_i(map_get_c(MD, "k")), i, j, c, init, it;
    int64_t *lab, *best_lab = NULL;
    if (to_matrix(T, A0, &X, &n, &p) < 0) return NONEV;
    if (k < 1 || k > n) return rt_error_kind(T, "value", "KMeans: k=%lld must be between 1 and the number of samples (%lld)", (long long)k, (long long)n);
    lab = (int64_t *)gc_alloc(sizeof(int64_t) * (size_t)n, GC_ATOMIC);
    for (init = 0; init < 10; init++) {
        double *cen = (double *)gc_alloc(sizeof(double) * (size_t)(k * p), GC_ATOMIC), inertia = 0;
        double *dist = (double *)gc_alloc(sizeof(double) * (size_t)n, GC_ATOMIC);
        /* k-means++ seeding */
        int64_t first = (int64_t)(rng_next(T->I) % (uint64_t)n);
        memcpy(cen, X + first * p, sizeof(double) * (size_t)p);
        for (c = 1; c < k; c++) {
            double tot = 0, r;
            for (i = 0; i < n; i++) {
                double bd = HUGE_VAL;
                int64_t q;
                for (q = 0; q < c; q++) { double d = 0; for (j = 0; j < p; j++) { double e = X[i * p + j] - cen[q * p + j]; d += e * e; } if (d < bd) bd = d; }
                dist[i] = bd;
                tot += bd;
            }
            r = rng_float(T->I) * tot;
            for (i = 0; i < n - 1 && r > dist[i]; i++) r -= dist[i];
            memcpy(cen + c * p, X + i * p, sizeof(double) * (size_t)p);
        }
        for (it = 0; it < 300; it++) {
            int changed = 0;
            for (i = 0; i < n; i++) {
                double bd = HUGE_VAL;
                int64_t bc = 0;
                for (c = 0; c < k; c++) { double d = 0; for (j = 0; j < p; j++) { double e = X[i * p + j] - cen[c * p + j]; d += e * e; } if (d < bd) { bd = d; bc = c; } }
                if (lab[i] != bc || it == 0) { changed = 1; lab[i] = bc; }
            }
            for (c = 0; c < k; c++) {
                int64_t cnt = 0;
                double *s = (double *)calloc((size_t)p, sizeof(double));
                for (i = 0; i < n; i++) if (lab[i] == c) { cnt++; for (j = 0; j < p; j++) s[j] += X[i * p + j]; }
                if (cnt) for (j = 0; j < p; j++) cen[c * p + j] = s[j] / (double)cnt;
                free(s);
            }
            if (!changed) break;
        }
        for (i = 0; i < n; i++) { double d = 0; for (j = 0; j < p; j++) { double e = X[i * p + j] - cen[lab[i] * p + j]; d += e * e; } inertia += d; }
        if (inertia < best_inertia) {
            best_inertia = inertia;
            best_c = cen;
            best_lab = (int64_t *)gc_alloc(sizeof(int64_t) * (size_t)n, GC_ATOMIC);
            memcpy(best_lab, lab, sizeof(int64_t) * (size_t)n);
        }
        interp_tick(T);
        CHECK(T);
    }
    {
        Value centers = list_new(k), labels = list_new(n);
        for (c = 0; c < k; c++) list_push(centers, vec_list(best_c + c * p, p));
        for (i = 0; i < n; i++) list_push(labels, v_int(best_lab[i]));
        map_set_c(MD, "centers", centers);
        map_set_c(MD, "labels", labels);
        map_set_c(MD, "inertia", v_float(best_inertia));
    }
    return self;
}
static Value km_predict(Ctx *T, Value self, Args *a) {
    double *X;
    int64_t n, p, i, c, j;
    Value cen = map_get_c(MD, "centers"), out;
    if (cen.t == T_NONE) return rt_error_kind(T, "value", "KMeans is not fitted yet; call fit(X) first");
    if (to_matrix(T, A0, &X, &n, &p) < 0) return NONEV;
    out = list_new(n);
    for (i = 0; i < n; i++) {
        double bd = HUGE_VAL;
        int64_t bc = 0;
        for (c = 0; c < AS_LIST(cen)->len; c++) {
            Value cv = AS_LIST(cen)->items[c];
            double d = 0;
            for (j = 0; j < p; j++) { double e = X[i * p + j] - num_f(AS_LIST(cv)->items[j]); d += e * e; }
            if (d < bd) { bd = d; bc = c; }
        }
        list_push(out, v_int(bc));
    }
    return out;
}
static Value km_centers(Ctx *T, Value self, Args *a) { (void)T; (void)a; return map_get_c(MD, "centers"); }
static Value km_labels(Ctx *T, Value self, Args *a) { (void)T; (void)a; return map_get_c(MD, "labels"); }
static Value km_inertia(Ctx *T, Value self, Args *a) { (void)T; (void)a; return map_get_c(MD, "inertia"); }

static Value ml_getattr(Ctx *T, Value self, Sym *name, int *found) {
    const char *k = cstr(map_get_c(MD, "kind"));
    static const struct { const char *kind, *n; BuiltinFn f; } tab[] = {
        {"LinearRegression", "fit", lr_fit}, {"LinearRegression", "predict", lr_predict}, {"LinearRegression", "r2Score", lr_r2},
        {"LinearRegression", "score", lr_r2}, {"LinearRegression", "coef", lr_coef}, {"LinearRegression", "intercept", lr_intercept},
        {"LogisticRegression", "fit", lg_fit}, {"LogisticRegression", "predict", lg_predict}, {"LogisticRegression", "proba", lg_proba},
        {"LogisticRegression", "predictProba", lg_proba}, {"LogisticRegression", "score", lg_score},
        {"KMeans", "fit", km_fit}, {"KMeans", "predict", km_predict}, {"KMeans", "centers", km_centers},
        {"KMeans", "labels", km_labels}, {"KMeans", "inertia", km_inertia}, {NULL, NULL, NULL}
    };
    int i;
    (void)T;
    for (i = 0; tab[i].n; i++) if (!strcmp(tab[i].kind, k) && !strcmp(tab[i].n, name->name)) { *found = 1; return mk_builtin_sym(name, tab[i].f, self); }
    *found = 0;
    return NONEV;
}
FN(ml_linreg) { Value m = mlm_new("LinearRegression"); (void)self; map_set_c(AS_NATIVE(m)->data, "alpha", v_float(arg_float(T, a, 0, "alpha", 0))); return m; }
FN(ml_ridge) { Value m = mlm_new("LinearRegression"); (void)self; map_set_c(AS_NATIVE(m)->data, "alpha", v_float(arg_float(T, a, 0, "alpha", 1.0))); return m; }
FN(ml_logreg) {
    Value m = mlm_new("LogisticRegression");
    (void)self;
    map_set_c(AS_NATIVE(m)->data, "lr", v_float(arg_float(T, a, 99, "lr", 0.5)));
    map_set_c(AS_NATIVE(m)->data, "iters", v_int(arg_int(T, a, 99, "iters", 500)));
    return m;
}
FN(ml_kmeans) { Value m = mlm_new("KMeans"); (void)self; map_set_c(AS_NATIVE(m)->data, "k", v_int(arg_int(T, a, 0, "k", 3))); return m; }
FN(ml_split) {
    Value X = want_list(T, A0, "trainTestSplit"), y, out, xtr, xte, ytr, yte;
    double ts = arg_float(T, a, 2, "test_size", arg_float(T, a, 99, "testSize", 0.2));
    int64_t seed = arg_int(T, a, 3, "seed", 42), n, i, nte;
    int64_t *perm;
    uint64_t saved[4];
    (void)self;
    CHECK(T);
    y = want_list(T, A1, "trainTestSplit");
    CHECK(T);
    n = AS_LIST(X)->len;
    if (AS_LIST(y)->len != n) return rt_error_kind(T, "value", "trainTestSplit: X and y lengths differ");
    perm = (int64_t *)gc_alloc(sizeof(int64_t) * (size_t)(n + 1), GC_ATOMIC);
    for (i = 0; i < n; i++) perm[i] = i;
    memcpy(saved, T->I->rng, sizeof saved);
    rng_seed(T->I, (uint64_t)seed);
    for (i = n - 1; i > 0; i--) { int64_t j = (int64_t)(rng_next(T->I) % (uint64_t)(i + 1)), t = perm[i]; perm[i] = perm[j]; perm[j] = t; }
    memcpy(T->I->rng, saved, sizeof saved);
    nte = (int64_t)ceil(ts * (double)n);
    xtr = list_new(n); xte = list_new(nte); ytr = list_new(n); yte = list_new(nte);
    for (i = 0; i < n; i++) {
        if (i < nte) { list_push(xte, AS_LIST(X)->items[perm[i]]); list_push(yte, AS_LIST(y)->items[perm[i]]); }
        else { list_push(xtr, AS_LIST(X)->items[perm[i]]); list_push(ytr, AS_LIST(y)->items[perm[i]]); }
    }
    out = list_new(4);
    list_push(out, xtr); list_push(out, xte); list_push(out, ytr); list_push(out, yte);
    return out;
}
FN(ml_accuracy) {
    Value p = want_list(T, A0, "accuracy"), y;
    int64_t i, ok = 0, n;
    (void)self;
    CHECK(T);
    y = want_list(T, A1, "accuracy");
    CHECK(T);
    n = AS_LIST(p)->len < AS_LIST(y)->len ? AS_LIST(p)->len : AS_LIST(y)->len;
    for (i = 0; i < n; i++) if (value_equal(AS_LIST(p)->items[i], AS_LIST(y)->items[i])) ok++;
    return v_float(n ? (double)ok / (double)n : 0.0);
}
FN(ml_mse) {
    Value p = want_list(T, A0, "mse"), y;
    int64_t i, n;
    double s = 0;
    (void)self;
    CHECK(T);
    y = want_list(T, A1, "mse");
    CHECK(T);
    n = AS_LIST(p)->len < AS_LIST(y)->len ? AS_LIST(p)->len : AS_LIST(y)->len;
    for (i = 0; i < n; i++) { double e = num_f(AS_LIST(p)->items[i]) - num_f(AS_LIST(y)->items[i]); s += e * e; }
    return v_float(n ? s / (double)n : 0.0);
}

/* ═══════════════════════════ DataFrame ════════════════════════════════ */
/* data: map column -> list ; extra: list of column names (order) */
static Value df_getattr(Ctx *T, Value self, Sym *name, int *found);
static void df_tostr(Ctx *T, Value self, SB *sb);
static const NativeType DF_T = { "DataFrame", df_getattr, NULL, df_tostr };
#define DFC (AS_NATIVE(self)->data)
#define DFN (AS_NATIVE(self)->extra)
static int64_t df_rows(Value self) { return AS_LIST(DFN)->len ? AS_LIST(map_get(NULL, DFC, AS_LIST(DFN)->items[0], NULL) ? map_get_c(DFC, cstr(AS_LIST(DFN)->items[0])) : list_new(0))->len : 0; }
static Value df_make(Value cols, Value names) { Value v = native_new(&DF_T, NULL); AS_NATIVE(v)->data = cols; AS_NATIVE(v)->extra = names; return v; }
static Value coerce_cell(Value v) {
    if (v.t == T_STR) {
        extern int wk_parse_int(const char *, int64_t *, int);
        extern int wk_parse_float(const char *, double *);
        int64_t i;
        double d;
        if (AS_STR(v)->len == 0) return v_none();
        if (wk_parse_int(AS_STR(v)->data, &i, 10) == 0) return v_int(i);
        if (wk_parse_float(AS_STR(v)->data, &d) == 0) return v_float(d);
    }
    return v;
}
static Value df_from_rows(Ctx *T, Value rows, int coerce) {
    Value cols = map_new(), names = list_new(8);
    int64_t r;
    for (r = 0; r < AS_LIST(rows)->len; r++) {
        Value row = AS_LIST(rows)->items[r], k, v;
        int64_t pos = 0;
        if (row.t != T_MAP) return rt_error_kind(T, "type", "DataFrame rows must be maps");
        while (map_iter(row, &pos, &k, &v)) {
            Value col;
            k = to_str(T, k);
            if (!map_get(NULL, cols, k, &col)) {
                int64_t f;
                col = list_new(AS_LIST(rows)->len);
                for (f = 0; f < r; f++) list_push(col, v_none());
                map_set(T, cols, k, col);
                list_push(names, k);
            }
            list_push(col, coerce ? coerce_cell(v) : v);
        }
        {
            int64_t c;
            for (c = 0; c < AS_LIST(names)->len; c++) {
                Value col = map_get_c(cols, cstr(AS_LIST(names)->items[c]));
                while (AS_LIST(col)->len < r + 1) list_push(col, v_none());
            }
        }
    }
    return df_make(cols, names);
}
static Value df_row(Value self, int64_t r) {
    Value m = map_new();
    int64_t c;
    for (c = 0; c < AS_LIST(DFN)->len; c++) {
        Value col = map_get_c(DFC, cstr(AS_LIST(DFN)->items[c]));
        map_set(NULL, m, AS_LIST(DFN)->items[c], r < AS_LIST(col)->len ? AS_LIST(col)->items[r] : v_none());
    }
    return m;
}
static Value df_rows_list(Value self) { Value l = list_new(df_rows(self)); int64_t r; for (r = 0; r < df_rows(self); r++) list_push(l, df_row(self, r)); return l; }
static Value df_take_idx(Value self, const int64_t *idx, int64_t n) {
    Value cols = map_new();
    int64_t c, i;
    for (c = 0; c < AS_LIST(DFN)->len; c++) {
        Value col = map_get_c(DFC, cstr(AS_LIST(DFN)->items[c])), nc = list_new(n);
        for (i = 0; i < n; i++) list_push(nc, AS_LIST(col)->items[idx[i]]);
        map_set(NULL, cols, AS_LIST(DFN)->items[c], nc);
    }
    return df_make(cols, list_from(AS_LIST(DFN)->items, AS_LIST(DFN)->len));
}
static void df_tostr(Ctx *T, Value self, SB *sb) {
    int64_t c, r, n = df_rows(self), shown = n > 20 ? 20 : n;
    int64_t *w = (int64_t *)calloc((size_t)AS_LIST(DFN)->len + 1, sizeof(int64_t));
    for (c = 0; c < AS_LIST(DFN)->len; c++) {
        Value col = map_get_c(DFC, cstr(AS_LIST(DFN)->items[c]));
        w[c] = (int64_t)strlen(cstr(AS_LIST(DFN)->items[c]));
        for (r = 0; r < shown; r++) { SB t; sb_init(&t); value_str(T, AS_LIST(col)->items[r], &t); if ((int64_t)t.len > w[c]) w[c] = (int64_t)t.len; sb_free(&t); }
    }
    sb_printf(sb, "%*s", (int)(n > 9 ? (n > 99 ? 3 : 2) : 1), "");
    for (c = 0; c < AS_LIST(DFN)->len; c++) sb_printf(sb, "  %*s", (int)w[c], cstr(AS_LIST(DFN)->items[c]));
    for (r = 0; r < shown; r++) {
        sb_printf(sb, "\n%*lld", (int)(n > 9 ? (n > 99 ? 3 : 2) : 1), (long long)r);
        for (c = 0; c < AS_LIST(DFN)->len; c++) {
            Value col = map_get_c(DFC, cstr(AS_LIST(DFN)->items[c]));
            SB t;
            sb_init(&t);
            value_str(T, AS_LIST(col)->items[r], &t);
            sb_printf(sb, "  %*s", (int)w[c], t.buf ? t.buf : "");
            sb_free(&t);
        }
    }
    if (n > shown) sb_printf(sb, "\n... (%lld rows)", (long long)n);
    free(w);
}
FN(dfm_head) { int64_t n = arg_int(T, a, 0, "n", 5), rows = df_rows(self), i, *idx; if (n > rows) n = rows; idx = (int64_t *)gc_alloc(sizeof(int64_t) * (size_t)(n + 1), GC_ATOMIC); for (i = 0; i < n; i++) idx[i] = i; return df_take_idx(self, idx, n); }
FN(dfm_tail) { int64_t n = arg_int(T, a, 0, "n", 5), rows = df_rows(self), i, *idx; if (n > rows) n = rows; idx = (int64_t *)gc_alloc(sizeof(int64_t) * (size_t)(n + 1), GC_ATOMIC); for (i = 0; i < n; i++) idx[i] = rows - n + i; return df_take_idx(self, idx, n); }
FN(dfm_shape) { Value l = list_new(2); (void)T; (void)a; list_push(l, v_int(df_rows(self))); list_push(l, v_int(AS_LIST(DFN)->len)); return l; }
FN(dfm_columns) { (void)T; (void)a; return list_from(AS_LIST(DFN)->items, AS_LIST(DFN)->len); }
FN(dfm_len) { (void)T; (void)a; return v_int(df_rows(self)); }
FN(dfm_toList) { (void)T; (void)a; return df_rows_list(self); }
FN(dfm_print) { SB sb; (void)a; sb_init(&sb); df_tostr(T, self, &sb); sb_putc(&sb, '\n'); sink_write(T->I, 0, sb.buf, sb.len); sb_free(&sb); return NONEV; }
FN(dfm_col) { Value c; if (!map_get(NULL, DFC, to_str(T, A0), &c)) return rt_error_kind(T, "name", "DataFrame has no column '%s'", cstr(to_str(T, A0))); return c; }
FN(dfm_filter) {
    Value col, val = A2;
    const char *op = arg_str(T, a, 1, "op", "==");
    int64_t n = df_rows(self), i, k = 0, *idx;
    if (A0.t == T_FUNC || A0.t == T_BUILTIN) {
        idx = (int64_t *)gc_alloc(sizeof(int64_t) * (size_t)(n + 1), GC_ATOMIC);
        for (i = 0; i < n; i++) { Value r = call1(T, A0, df_row(self, i)); CHECK(T); if (truthy(r)) idx[k++] = i; }
        return df_take_idx(self, idx, k);
    }
    if (!map_get(NULL, DFC, to_str(T, A0), &col)) return rt_error_kind(T, "name", "DataFrame has no column '%s'", cstr(to_str(T, A0)));
    idx = (int64_t *)gc_alloc(sizeof(int64_t) * (size_t)(n + 1), GC_ATOMIC);
    for (i = 0; i < n; i++) {
        int ok, c;
        Value x = AS_LIST(col)->items[i];
        int keep;
        if (!strcmp(op, "==")) keep = value_equal(x, val);
        else if (!strcmp(op, "!=")) keep = !value_equal(x, val);
        else {
            if (x.t == T_NONE) continue;
            c = value_compare(NULL, x, val, &ok);
            if (!ok) continue;
            keep = !strcmp(op, ">") ? c > 0 : !strcmp(op, "<") ? c < 0 : !strcmp(op, ">=") ? c >= 0 : !strcmp(op, "<=") ? c <= 0 : 0;
        }
        if (keep) idx[k++] = i;
    }
    return df_take_idx(self, idx, k);
}
FN(dfm_sortBy) {
    Value col, rows;
    int asc = arg_present(a, 1, "asc") ? truthy(argn(a, 1, "asc")) : 1;
    int64_t n = df_rows(self), i, j, *idx;
    if (has_kw(a, "ascending")) asc = truthy(kwarg(a, "ascending"));
    if (!map_get(NULL, DFC, to_str(T, A0), &col)) return rt_error_kind(T, "name", "DataFrame has no column '%s'", cstr(to_str(T, A0)));
    idx = (int64_t *)gc_alloc(sizeof(int64_t) * (size_t)(n + 1), GC_ATOMIC);
    for (i = 0; i < n; i++) idx[i] = i;
    for (i = 1; i < n; i++) for (j = i; j > 0; j--) {
        int ok, c = value_compare(NULL, AS_LIST(col)->items[idx[j - 1]], AS_LIST(col)->items[idx[j]], &ok);
        if (!ok || (asc ? c <= 0 : c >= 0)) break;
        { int64_t t = idx[j]; idx[j] = idx[j - 1]; idx[j - 1] = t; }
    }
    (void)rows;
    return df_take_idx(self, idx, n);
}
FN(dfm_select) {
    Value cols = map_new(), names = list_new(a->argc);
    int i;
    Value src = (a->argc == 1 && A0.t == T_LIST) ? A0 : list_from(a->argv, a->argc);
    for (i = 0; i < AS_LIST(src)->len; i++) {
        Value nm = to_str(T, AS_LIST(src)->items[i]), c;
        if (!map_get(NULL, DFC, nm, &c)) return rt_error_kind(T, "name", "DataFrame has no column '%s'", AS_STR(nm)->data);
        map_set(T, cols, nm, c);
        list_push(names, nm);
    }
    return df_make(cols, names);
}
FN(dfm_dropNA) {
    int64_t n = df_rows(self), i, c, k = 0, *idx = (int64_t *)gc_alloc(sizeof(int64_t) * (size_t)(n + 1), GC_ATOMIC);
    (void)T; (void)a;
    for (i = 0; i < n; i++) {
        int ok = 1;
        for (c = 0; c < AS_LIST(DFN)->len; c++) if (AS_LIST(map_get_c(DFC, cstr(AS_LIST(DFN)->items[c])))->items[i].t == T_NONE) ok = 0;
        if (ok) idx[k++] = i;
    }
    return df_take_idx(self, idx, k);
}
FN(dfm_fillNA) {
    Value cols = map_new();
    int64_t c, i;
    (void)T;
    for (c = 0; c < AS_LIST(DFN)->len; c++) {
        Value col = map_get_c(DFC, cstr(AS_LIST(DFN)->items[c])), nc = list_new(AS_LIST(col)->len);
        for (i = 0; i < AS_LIST(col)->len; i++) list_push(nc, AS_LIST(col)->items[i].t == T_NONE ? A0 : AS_LIST(col)->items[i]);
        map_set(NULL, cols, AS_LIST(DFN)->items[c], nc);
    }
    return df_make(cols, list_from(AS_LIST(DFN)->items, AS_LIST(DFN)->len));
}
static Value df_agg(Ctx *T, Value self, const char *how) {
    /* self: grouped native {data: df, extra: key column} */
    Value df = AS_NATIVE(self)->data, keycol = AS_NATIVE(self)->extra, groups = map_new(), order = list_new(8), outrows = list_new(8);
    Value kc = map_get_c(AS_NATIVE(df)->data, cstr(keycol)), names = AS_NATIVE(df)->extra;
    int64_t i, g, c, n = AS_LIST(kc)->len;
    for (i = 0; i < n; i++) {
        Value k = AS_LIST(kc)->items[i], idx;
        if (!map_get(T, groups, k, &idx)) { idx = list_new(4); map_set(T, groups, k, idx); list_push(order, k); }
        list_push(idx, v_int(i));
    }
    for (g = 0; g < AS_LIST(order)->len; g++) {
        Value k = AS_LIST(order)->items[g], idx = map_get_c(groups, cstr(to_str(T, k))), row = map_new();
        map_get(NULL, groups, k, &idx);
        map_set(T, row, keycol, k);
        for (c = 0; c < AS_LIST(names)->len; c++) {
            Value nm = AS_LIST(names)->items[c], col = map_get_c(AS_NATIVE(df)->data, cstr(nm));
            double s = 0, mx = -HUGE_VAL, mn = HUGE_VAL;
            int64_t cnt = 0, j;
            int numeric = 1;
            if (value_equal(nm, keycol)) continue;
            for (j = 0; j < AS_LIST(idx)->len; j++) {
                Value x = AS_LIST(col)->items[AS_LIST(idx)->items[j].u.i];
                if (x.t == T_NONE) continue;
                if (!IS_NUM(x)) { numeric = 0; cnt++; continue; }
                s += num_f(x); cnt++;
                if (num_f(x) > mx) mx = num_f(x);
                if (num_f(x) < mn) mn = num_f(x);
            }
            if (!strcmp(how, "count")) map_set(T, row, nm, v_int(cnt));
            else if (!numeric) continue;
            else if (!strcmp(how, "sum")) map_set(T, row, nm, v_float(s));
            else if (!strcmp(how, "mean")) map_set(T, row, nm, cnt ? v_float(s / (double)cnt) : v_none());
            else if (!strcmp(how, "max")) map_set(T, row, nm, cnt ? v_float(mx) : v_none());
            else if (!strcmp(how, "min")) map_set(T, row, nm, cnt ? v_float(mn) : v_none());
        }
        list_push(outrows, row);
    }
    return df_from_rows(T, outrows, 0);
}
static Value gb_getattr(Ctx *T, Value self, Sym *name, int *found);
static const NativeType GB_T = { "GroupBy", gb_getattr, NULL, NULL };
FN(gb_sum) { (void)a; return df_agg(T, self, "sum"); }
FN(gb_mean) { (void)a; return df_agg(T, self, "mean"); }
FN(gb_count) { (void)a; return df_agg(T, self, "count"); }
FN(gb_max) { (void)a; return df_agg(T, self, "max"); }
FN(gb_min) { (void)a; return df_agg(T, self, "min"); }
static Value gb_getattr(Ctx *T, Value self, Sym *name, int *found) {
    static const struct { const char *n; BuiltinFn f; } tab[] = { {"sum", gb_sum}, {"mean", gb_mean}, {"count", gb_count}, {"max", gb_max}, {"min", gb_min}, {NULL, NULL} };
    int i;
    (void)T;
    for (i = 0; tab[i].n; i++) if (!strcmp(tab[i].n, name->name)) { *found = 1; return mk_builtin_sym(name, tab[i].f, self); }
    *found = 0;
    return NONEV;
}
FN(dfm_groupBy) { Value g = native_new(&GB_T, NULL); AS_NATIVE(g)->data = self; AS_NATIVE(g)->extra = to_str(T, A0); (void)a; return g; }
FN(dfm_describe) {
    SB sb;
    int64_t c;
    (void)a;
    sb_init(&sb);
    sb_printf(&sb, "%-12s %8s %12s %12s %12s %12s", "column", "count", "mean", "std", "min", "max");
    for (c = 0; c < AS_LIST(DFN)->len; c++) {
        Value col = map_get_c(DFC, cstr(AS_LIST(DFN)->items[c]));
        double s = 0, s2 = 0, mn = HUGE_VAL, mx = -HUGE_VAL;
        int64_t i, cnt = 0;
        for (i = 0; i < AS_LIST(col)->len; i++) { Value x = AS_LIST(col)->items[i]; if (!IS_NUM(x)) continue; s += num_f(x); s2 += num_f(x) * num_f(x); cnt++; if (num_f(x) < mn) mn = num_f(x); if (num_f(x) > mx) mx = num_f(x); }
        if (!cnt) continue;
        {
            double m = s / (double)cnt, sd = cnt > 1 ? sqrt((s2 - (double)cnt * m * m) / (double)(cnt - 1)) : 0;
            sb_printf(&sb, "\n%-12s %8lld %12.4f %12.4f %12.4f %12.4f", cstr(AS_LIST(DFN)->items[c]), (long long)cnt, m, sd, mn, mx);
        }
    }
    (void)T;
    return str_from_sb(&sb);
}
FN(dfm_toCSV) {
    Value rows = df_rows_list(self), csvmod = env_find(T->I->builtins, sym_c("csv"))->v, fn;
    Args b;
    Value av[3];
    fn = get_attr(T, csvmod, sym_c("dump"));
    CHECK(T);
    memset(&b, 0, sizeof b);
    av[0] = A0; av[1] = rows; av[2] = DFN;
    b.argc = 3; b.argv = av;
    return call_value(T, fn, &b);
}
static Value df_getattr(Ctx *T, Value self, Sym *name, int *found) {
    static const struct { const char *n; BuiltinFn f; int prop; } tab[] = {
        {"head", dfm_head, 0}, {"tail", dfm_tail, 0}, {"shape", dfm_shape, 0}, {"columns", dfm_columns, 0}, {"len", dfm_len, 0},
        {"toList", dfm_toList, 0}, {"rows", dfm_toList, 0}, {"print", dfm_print, 0}, {"col", dfm_col, 0}, {"column", dfm_col, 0},
        {"filter", dfm_filter, 0}, {"sortBy", dfm_sortBy, 0}, {"select", dfm_select, 0}, {"dropNA", dfm_dropNA, 0},
        {"fillNA", dfm_fillNA, 0}, {"groupBy", dfm_groupBy, 0}, {"describe", dfm_describe, 0}, {"toCSV", dfm_toCSV, 0},
        {NULL, NULL, 0}
    };
    int i;
    Value c;
    (void)T;
    for (i = 0; tab[i].n; i++) if (!strcmp(tab[i].n, name->name)) { *found = 1; return mk_builtin_sym(name, tab[i].f, self); }
    if (map_get(NULL, DFC, name->str, &c)) { *found = 1; return c; }
    *found = 0;
    return NONEV;
}
Value df_iter_list(Ctx *T, Value v, int *handled) {
    (void)T;
    *handled = 0;
    if (v.t == T_NATIVE && AS_NATIVE(v)->type == &DF_T) { *handled = 1; return df_rows_list(v); }
    return NONEV;
}
Value df_index(Ctx *T, Value v, Value idx, int *handled) {
    Value c;
    *handled = 0;
    if (!(v.t == T_NATIVE && AS_NATIVE(v)->type == &DF_T)) return NONEV;
    *handled = 1;
    if (idx.t == T_STR) { if (map_get(NULL, AS_NATIVE(v)->data, idx, &c)) return c; return rt_error_kind(T, "name", "DataFrame has no column '%s'", AS_STR(idx)->data); }
    if (idx.t == T_INT) { if (idx.u.i < 0 || idx.u.i >= df_rows(v)) return rt_error_kind(T, "index", "row %lld out of range", (long long)idx.u.i); return df_row(v, idx.u.i); }
    return rt_error_kind(T, "type", "DataFrame index must be a column name or row number");
}
FN(df_readCSV) {
    Value csvmod = env_find(T->I->builtins, sym_c("csv"))->v, fn, rows;
    (void)self;
    fn = get_attr(T, csvmod, sym_c("load"));
    CHECK(T);
    rows = call1(T, fn, A0);
    CHECK(T);
    return df_from_rows(T, rows, 1);
}
FN(df_readJSON) {
    Value jsonmod = env_find(T->I->builtins, sym_c("json"))->v, fn, rows;
    (void)self;
    fn = get_attr(T, jsonmod, sym_c("load"));
    CHECK(T);
    rows = call1(T, fn, A0);
    CHECK(T);
    if (rows.t != T_LIST) return rt_error_kind(T, "type", "DataFrame.readJSON expects a JSON array of objects");
    return df_from_rows(T, rows, 0);
}
FN(df_from) {
    Value d = A0;
    (void)self;
    if (d.t == T_LIST) return df_from_rows(T, d, 0);
    if (d.t == T_MAP) {
        Value cols = map_new(), names = list_new(8), k, v;
        int64_t pos = 0;
        while (map_iter(d, &pos, &k, &v)) {
            Value l = want_list(T, v, "DataFrame.from");
            CHECK(T);
            k = to_str(T, k);
            map_set(T, cols, k, l);
            list_push(names, k);
        }
        return df_make(cols, names);
    }
    return rt_error_kind(T, "type", "DataFrame.from expects a map of columns or a list of row maps");
}

/* ═══════════════════════════ plot (SVG) ═══════════════════════════════ */
typedef struct PlotState { Value series; Value title, xlabel, ylabel; } PlotState;
static Value plot_state;   /* map */
static Value plot_get(void) {
    if (plot_state.t != T_MAP) {
        plot_state = map_new();
        gc_pin(plot_state.u.p);
        map_set_c(plot_state, "series", list_new(4));
    }
    return plot_state;
}
static void plot_add(Ctx *T, const char *kind, Value x, Value y, Value label) {
    Value s = map_new(), st = plot_get();
    (void)T;
    map_set_c(s, "kind", str_c(kind));
    map_set_c(s, "x", x);
    map_set_c(s, "y", y);
    map_set_c(s, "label", label);
    list_push(map_get_c(st, "series"), s);
}
static Value ensure_xy(Ctx *T, Args *a, Value *x, Value *y) {
    *x = argn(a, 0, "x");
    *y = argn(a, 1, "y");
    if (y->t == T_NONE && x->t != T_NONE) { *y = *x; *x = v_none(); }
    *y = want_list(T, *y, "plot");
    CHECK(T);
    if (x->t == T_NONE) { int64_t i; *x = list_new(AS_LIST(*y)->len); for (i = 0; i < AS_LIST(*y)->len; i++) list_push(*x, v_int(i)); }
    else *x = want_list(T, *x, "plot");
    return NONEV;
}
FN(pl_line) { Value x, y; (void)self; ensure_xy(T, a, &x, &y); CHECK(T); plot_add(T, "line", x, y, kwarg(a, "label")); if (kwarg(a, "title").t == T_STR) map_set_c(plot_get(), "title", kwarg(a, "title")); return NONEV; }
FN(pl_scatter) { Value x, y; (void)self; ensure_xy(T, a, &x, &y); CHECK(T); plot_add(T, "scatter", x, y, kwarg(a, "label")); if (kwarg(a, "title").t == T_STR) map_set_c(plot_get(), "title", kwarg(a, "title")); return NONEV; }
FN(pl_bar) { Value x, y; (void)self; ensure_xy(T, a, &x, &y); CHECK(T); plot_add(T, "bar", x, y, kwarg(a, "label")); if (kwarg(a, "title").t == T_STR) map_set_c(plot_get(), "title", kwarg(a, "title")); return NONEV; }
FN(pl_hist) {
    Value d = want_list(T, A0, "plot.hist"), xs, ys;
    int64_t bins = arg_int(T, a, 1, "bins", 10), i;
    double mn = HUGE_VAL, mx = -HUGE_VAL;
    (void)self;
    CHECK(T);
    if (bins < 1) bins = 1;
    for (i = 0; i < AS_LIST(d)->len; i++) { double v = num_f(AS_LIST(d)->items[i]); if (v < mn) mn = v; if (v > mx) mx = v; }
    if (mx <= mn) mx = mn + 1;
    xs = list_new(bins); ys = list_new(bins);
    for (i = 0; i < bins; i++) { list_push(xs, v_float(mn + (mx - mn) * ((double)i + 0.5) / (double)bins)); list_push(ys, v_int(0)); }
    for (i = 0; i < AS_LIST(d)->len; i++) {
        int64_t b = (int64_t)((num_f(AS_LIST(d)->items[i]) - mn) / (mx - mn) * (double)bins);
        if (b >= bins) b = bins - 1;
        if (b < 0) b = 0;
        AS_LIST(ys)->items[b].u.i++;
    }
    plot_add(T, "bar", xs, ys, kwarg(a, "label"));
    return NONEV;
}
FN(pl_title) { (void)self; (void)T; map_set_c(plot_get(), "title", to_str(T, A0)); return NONEV; }
FN(pl_xlabel) { (void)self; (void)T; map_set_c(plot_get(), "xlabel", to_str(T, A0)); return NONEV; }
FN(pl_ylabel) { (void)self; (void)T; map_set_c(plot_get(), "ylabel", to_str(T, A0)); return NONEV; }
FN(pl_clear) { (void)self; (void)T; (void)a; map_set_c(plot_get(), "series", list_new(4)); map_set_c(plot_get(), "title", v_none()); map_set_c(plot_get(), "xlabel", v_none()); map_set_c(plot_get(), "ylabel", v_none()); return NONEV; }
static void svg_text(SB *sb, const char *s) {
    for (; *s; s++) {
        if (*s == '<') sb_puts(sb, "&lt;"); else if (*s == '>') sb_puts(sb, "&gt;"); else if (*s == '&') sb_puts(sb, "&amp;"); else sb_putc(sb, *s);
    }
}
static Value plot_svg(Ctx *T) {
    Value st = plot_get(), series = map_get_c(st, "series");
    static const char *colors[] = { "#4C72B0", "#DD8452", "#55A868", "#C44E52", "#8172B3", "#937860" };
    double x0 = HUGE_VAL, x1 = -HUGE_VAL, y0 = HUGE_VAL, y1 = -HUGE_VAL;
    double W = 800, H = 500, L = 70, R = 20, Tp = 50, B = 60;
    int64_t s, i;
    SB sb;
    int has_bar = 0;
    for (s = 0; s < AS_LIST(series)->len; s++) {
        Value se = AS_LIST(series)->items[s], xs = map_get_c(se, "x"), ys = map_get_c(se, "y");
        if (str_eq_c(map_get_c(se, "kind"), "bar")) has_bar = 1;
        for (i = 0; i < AS_LIST(ys)->len && i < AS_LIST(xs)->len; i++) {
            double xv = num_f(AS_LIST(xs)->items[i]), yv = num_f(AS_LIST(ys)->items[i]);
            if (xv < x0) x0 = xv; if (xv > x1) x1 = xv; if (yv < y0) y0 = yv; if (yv > y1) y1 = yv;
        }
    }
    if (x0 > x1) { x0 = 0; x1 = 1; y0 = 0; y1 = 1; }
    if (has_bar && y0 > 0) y0 = 0;
    if (x1 == x0) x1 = x0 + 1;
    if (y1 == y0) y1 = y0 + 1;
    {
        double px = (x1 - x0) * 0.04, py = (y1 - y0) * 0.06;
        x0 -= px; x1 += px; if (!(has_bar && y0 == 0)) y0 -= py; y1 += py;
    }
    sb_init(&sb);
    sb_printf(&sb, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%g\" height=\"%g\" viewBox=\"0 0 %g %g\" font-family=\"sans-serif\" font-size=\"12\">\n", W, H, W, H);
    sb_printf(&sb, "<rect width=\"100%%\" height=\"100%%\" fill=\"white\"/>\n");
    sb_printf(&sb, "<rect x=\"%g\" y=\"%g\" width=\"%g\" height=\"%g\" fill=\"none\" stroke=\"#333\"/>\n", L, Tp, W - L - R, H - Tp - B);
    for (i = 0; i <= 5; i++) {
        double gy = Tp + (H - Tp - B) * (double)i / 5.0, gx = L + (W - L - R) * (double)i / 5.0;
        sb_printf(&sb, "<line x1=\"%g\" y1=\"%g\" x2=\"%g\" y2=\"%g\" stroke=\"#ddd\"/>\n", L, gy, W - R, gy);
        sb_printf(&sb, "<text x=\"%g\" y=\"%g\" text-anchor=\"end\">%.3g</text>\n", L - 6, gy + 4, y1 - (y1 - y0) * (double)i / 5.0);
        sb_printf(&sb, "<text x=\"%g\" y=\"%g\" text-anchor=\"middle\">%.3g</text>\n", gx, H - B + 18, x0 + (x1 - x0) * (double)i / 5.0);
    }
#define PX(v) (L + ((v) - x0) / (x1 - x0) * (W - L - R))
#define PY(v) (Tp + (y1 - (v)) / (y1 - y0) * (H - Tp - B))
    for (s = 0; s < AS_LIST(series)->len; s++) {
        Value se = AS_LIST(series)->items[s], xs = map_get_c(se, "x"), ys = map_get_c(se, "y");
        const char *kind = cstr(map_get_c(se, "kind")), *col = colors[s % 6];
        int64_t n = AS_LIST(ys)->len < AS_LIST(xs)->len ? AS_LIST(ys)->len : AS_LIST(xs)->len;
        if (!strcmp(kind, "line")) {
            sb_printf(&sb, "<polyline fill=\"none\" stroke=\"%s\" stroke-width=\"2\" points=\"", col);
            for (i = 0; i < n; i++) sb_printf(&sb, "%.2f,%.2f ", PX(num_f(AS_LIST(xs)->items[i])), PY(num_f(AS_LIST(ys)->items[i])));
            sb_puts(&sb, "\"/>\n");
        } else if (!strcmp(kind, "scatter")) {
            for (i = 0; i < n; i++) sb_printf(&sb, "<circle cx=\"%.2f\" cy=\"%.2f\" r=\"3\" fill=\"%s\"/>\n", PX(num_f(AS_LIST(xs)->items[i])), PY(num_f(AS_LIST(ys)->items[i])), col);
        } else {
            double bw = (W - L - R) / (double)(n ? n : 1) * 0.8;
            for (i = 0; i < n; i++) {
                double cx = PX(num_f(AS_LIST(xs)->items[i])), top = PY(num_f(AS_LIST(ys)->items[i])), base = PY(y0 < 0 && y1 > 0 ? 0 : y0);
                sb_printf(&sb, "<rect x=\"%.2f\" y=\"%.2f\" width=\"%.2f\" height=\"%.2f\" fill=\"%s\"/>\n", cx - bw / 2, top < base ? top : base, bw, fabs(base - top), col);
            }
        }
        if (map_get_c(se, "label").t == T_STR) {
            sb_printf(&sb, "<rect x=\"%g\" y=\"%g\" width=\"12\" height=\"12\" fill=\"%s\"/><text x=\"%g\" y=\"%g\">", W - R - 180, Tp + 10 + 18 * (double)s, col, W - R - 162, Tp + 21 + 18 * (double)s);
            svg_text(&sb, cstr(map_get_c(se, "label")));
            sb_puts(&sb, "</text>\n");
        }
    }
#undef PX
#undef PY
    if (map_get_c(st, "title").t == T_STR) { sb_printf(&sb, "<text x=\"%g\" y=\"30\" text-anchor=\"middle\" font-size=\"16\">", W / 2); svg_text(&sb, cstr(map_get_c(st, "title"))); sb_puts(&sb, "</text>\n"); }
    if (map_get_c(st, "xlabel").t == T_STR) { sb_printf(&sb, "<text x=\"%g\" y=\"%g\" text-anchor=\"middle\">", W / 2, H - 15); svg_text(&sb, cstr(map_get_c(st, "xlabel"))); sb_puts(&sb, "</text>\n"); }
    if (map_get_c(st, "ylabel").t == T_STR) { sb_printf(&sb, "<text x=\"18\" y=\"%g\" text-anchor=\"middle\" transform=\"rotate(-90 18 %g)\">", H / 2, H / 2); svg_text(&sb, cstr(map_get_c(st, "ylabel"))); sb_puts(&sb, "</text>\n"); }
    sb_puts(&sb, "</svg>\n");
    (void)T;
    return str_from_sb(&sb);
}
FN(pl_svg) { (void)self; (void)a; return plot_svg(T); }
FN(pl_save) {
    const char *path = arg_str(T, a, 0, "path", "plot.svg");
    SB p;
    Value svg;
    size_t n;
    (void)self;
    CHECK(T);
    sb_init(&p);
    sb_puts(&p, path);
    n = strlen(path);
    if (n > 4 && (!strcmp(path + n - 4, ".png") || !strcmp(path + n - 4, ".jpg") || !strcmp(path + n - 4, ".pdf"))) {
        p.len -= 4;
        p.buf[p.len] = 0;
        sb_puts(&p, ".svg");
        {
            char msg[1200];
            snprintf(msg, sizeof msg, "[plot] raster formats are not built in; wrote %s (SVG) instead of %s\n", p.buf, path);
            sink_write(T->I, 1, msg, strlen(msg));
        }
    }
    if (policy_path(T, p.buf, 1) < 0) { sb_free(&p); return NONEV; }
    svg = plot_svg(T);
    if (plat_write_file(p.buf, AS_STR(svg)->data, (size_t)AS_STR(svg)->len, 0) < 0) { Value e = rt_error_kind(T, "io", "cannot write '%s'", p.buf); sb_free(&p); return e; }
    {
        Value r = str_c(p.buf);
        sb_free(&p);
        return r;
    }
}
FN(pl_show) { (void)self; (void)a; { const char *m = "[plot] no display available; use plot.save(\"chart.svg\")\n"; sink_write(T->I, 1, m, strlen(m)); } return NONEV; }

/* ═══════════════════════════ GPU (OpenCL detection) ═══════════════════ */
typedef int32_t cl_int;
typedef uint32_t cl_uint;
static struct {
    int tried, ok;
    cl_int (*GetPlatformIDs)(cl_uint, void **, cl_uint *);
    cl_int (*GetDeviceIDs)(void *, uint64_t, cl_uint, void **, cl_uint *);
    cl_int (*GetDeviceInfo)(void *, cl_uint, size_t, void *, size_t *);
    void *(*CreateContext)(const intptr_t *, cl_uint, void *const *, void *, void *, cl_int *);
    void *(*CreateProgramWithSource)(void *, cl_uint, const char **, const size_t *, cl_int *);
    cl_int (*BuildProgram)(void *, cl_uint, void *const *, const char *, void *, void *);
    cl_int (*GetProgramBuildInfo)(void *, void *, cl_uint, size_t, void *, size_t *);
} ocl;
static int ocl_load(void) {
    static const char *names[] = {
#ifdef _WIN32
        "OpenCL.dll",
#elif defined(__APPLE__)
        "/System/Library/Frameworks/OpenCL.framework/OpenCL",
#else
        "libOpenCL.so.1", "libOpenCL.so",
#endif
        NULL
    };
    int i;
    void *h = NULL;
    if (ocl.tried) return ocl.ok;
    ocl.tried = 1;
    for (i = 0; names[i] && !h; i++) h = plat_dlopen(names[i]);
    if (!h) return 0;
    *(void **)&ocl.GetPlatformIDs = plat_dlsym(h, "clGetPlatformIDs");
    *(void **)&ocl.GetDeviceIDs = plat_dlsym(h, "clGetDeviceIDs");
    *(void **)&ocl.GetDeviceInfo = plat_dlsym(h, "clGetDeviceInfo");
    *(void **)&ocl.CreateContext = plat_dlsym(h, "clCreateContext");
    *(void **)&ocl.CreateProgramWithSource = plat_dlsym(h, "clCreateProgramWithSource");
    *(void **)&ocl.BuildProgram = plat_dlsym(h, "clBuildProgram");
    *(void **)&ocl.GetProgramBuildInfo = plat_dlsym(h, "clGetProgramBuildInfo");
    ocl.ok = ocl.GetPlatformIDs && ocl.GetDeviceIDs && ocl.GetDeviceInfo;
    return ocl.ok;
}
static int ocl_devices(void **devs, int max) {
    void *plats[8];
    cl_uint np = 0, i;
    int n = 0;
    if (!ocl_load() || ocl.GetPlatformIDs(8, plats, &np) != 0) return 0;
    for (i = 0; i < np && i < 8; i++) {
        cl_uint nd = 0;
        if (ocl.GetDeviceIDs(plats[i], 0xFFFFFFFF /* ALL */, (cl_uint)(max - n), devs + n, &nd) == 0) n += (int)nd;
    }
    return n;
}
FN(gpu_available) { void *d[16]; (void)T; (void)self; (void)a; return v_bool(ocl_devices(d, 16) > 0); }
FN(gpu_devices) {
    void *d[16];
    int n = ocl_devices(d, 16), i;
    Value out = list_new(n);
    (void)T; (void)self; (void)a;
    for (i = 0; i < n; i++) {
        char name[256];
        size_t len = 0;
        if (ocl.GetDeviceInfo(d[i], 0x102B /* CL_DEVICE_NAME */, sizeof name, name, &len) == 0) list_push(out, str_c(name));
    }
    return out;
}
FN(gpu_run) {
    void *d[16];
    int n = ocl_devices(d, 16);
    const char *src = arg_str(T, a, 0, "kernel", "");
    cl_int err = 0;
    void *ctx, *prog;
    (void)self;
    if (n == 0) return box_new(T_ERR, str_c("no OpenCL device available"));
    if (!ocl.CreateContext || !ocl.CreateProgramWithSource || !ocl.BuildProgram) return box_new(T_ERR, str_c("OpenCL runtime is incomplete"));
    ctx = ocl.CreateContext(NULL, 1, d, NULL, NULL, &err);
    if (!ctx || err) return box_new(T_ERR, str_fmt("clCreateContext failed (%d)", err));
    prog = ocl.CreateProgramWithSource(ctx, 1, &src, NULL, &err);
    if (!prog || err) return box_new(T_ERR, str_fmt("clCreateProgramWithSource failed (%d)", err));
    if (ocl.BuildProgram(prog, 1, d, NULL, NULL, NULL) != 0) {
        char log[4096];
        size_t len = 0;
        log[0] = 0;
        if (ocl.GetProgramBuildInfo) ocl.GetProgramBuildInfo(prog, d[0], 0x1183 /* BUILD_LOG */, sizeof log, log, &len);
        return box_new(T_ERR, str_fmt("kernel build failed: %s", log));
    }
    return box_new(T_OK, v_bool(1));
}

void mod_ml_install(Interp *I) {
    Module *t = module_new("tensor"), *ad = module_new("ad"), *pl = module_new("pipeline"), *md = module_new("model"),
           *ml = module_new("ml"), *df = module_new("DataFrame"), *plot = module_new("plot"), *gpu = module_new("gpu");
    module_fn(t, "zeros", t_zeros); module_fn(t, "ones", t_ones); module_fn(t, "fill", t_fill); module_fn(t, "full", t_full);
    module_fn(t, "from", t_from); module_fn(t, "linspace", t_linspace); module_fn(t, "arange", t_arange);
    module_fn(t, "eye", t_eye); module_fn(t, "rand", t_rand); module_fn(t, "randn", t_randn);
    env_define(I->builtins, t->name, v_obj(T_MODULE, t), 0);
    module_fn(ad, "dual", ad_dual); module_fn(ad, "grad", ad_grad); module_fn(ad, "gradient", ad_gradient);
    module_fn(ad, "value", ad_value); module_fn(ad, "deriv", ad_deriv); module_fn(ad, "sin", ad_sin); module_fn(ad, "cos", ad_cos);
    module_fn(ad, "exp", ad_exp); module_fn(ad, "log", ad_log); module_fn(ad, "sqrt", ad_sqrt); module_fn(ad, "pow", ad_pow);
    module_fn(ad, "tanh", ad_tanh); module_fn(ad, "sigmoid", ad_sigmoid);
    env_define(I->builtins, ad->name, v_obj(T_MODULE, ad), 0);
    module_fn(pl, "from", pl_from);
    env_define(I->builtins, pl->name, v_obj(T_MODULE, pl), 0);
    module_fn(md, "save", md_save); module_fn(md, "load", md_load); module_fn(md, "meta", md_meta);
    module_fn(md, "setMeta", md_setMeta); module_fn(md, "loadGGUF", md_loadGGUF); module_fn(md, "loadONNX", md_loadONNX);
    env_define(I->builtins, md->name, v_obj(T_MODULE, md), 0);
    module_fn(ml, "LinearRegression", ml_linreg); module_fn(ml, "Ridge", ml_ridge); module_fn(ml, "LogisticRegression", ml_logreg);
    module_fn(ml, "KMeans", ml_kmeans); module_fn(ml, "trainTestSplit", ml_split); module_fn(ml, "accuracy", ml_accuracy);
    module_fn(ml, "mse", ml_mse);
    env_define(I->builtins, ml->name, v_obj(T_MODULE, ml), 0);
    module_fn(df, "readCSV", df_readCSV); module_fn(df, "readJSON", df_readJSON); module_fn(df, "from", df_from);
    module_fn(df, "fromList", df_from);
    env_define(I->builtins, df->name, v_obj(T_MODULE, df), 0);
    module_fn(plot, "line", pl_line); module_fn(plot, "scatter", pl_scatter); module_fn(plot, "bar", pl_bar);
    module_fn(plot, "hist", pl_hist); module_fn(plot, "title", pl_title); module_fn(plot, "xlabel", pl_xlabel);
    module_fn(plot, "ylabel", pl_ylabel); module_fn(plot, "clear", pl_clear); module_fn(plot, "save", pl_save);
    module_fn(plot, "show", pl_show); module_fn(plot, "svg", pl_svg);
    env_define(I->builtins, plot->name, v_obj(T_MODULE, plot), 0);
    module_fn(gpu, "available", gpu_available); module_fn(gpu, "devices", gpu_devices); module_fn(gpu, "run", gpu_run);
    env_define(I->builtins, gpu->name, v_obj(T_MODULE, gpu), 0);
}
