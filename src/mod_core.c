/* mod_core.c — standard library modules: math stats rand time os file fs json csv yaml regex crypto */
#include "waka.h"
#include "wre.h"
#include "whash.h"
#include "wyaml.h"
#include <math.h>
#include <ctype.h>
#include <time.h>
#include <errno.h>

int wk_parse_int(const char *s, int64_t *out, int base);
int wk_parse_float(const char *s, double *out);
void wk_put_utf8(SB *b, uint32_t cp);

#define A0 argn(a, 0, NULL)
#define A1 argn(a, 1, NULL)
#define A2 argn(a, 2, NULL)
#define FN(name) static Value name(Ctx *T, Value self, Args *a)
#define UNUSED (void)self; (void)T; (void)a

static double need_num(Ctx *T, Value v, const char *fn) {
    if (IS_NUM(v)) return num_f(v);
    if (v.t == T_DUAL) return AS_DUAL(v)->val;
    rt_error_kind(T, "type", "%s expects a number, got %s", fn, type_name(v));
    return 0;
}
static const char *need_str(Ctx *T, Value v, const char *fn) {
    if (v.t == T_STR) return AS_STR(v)->data;
    rt_error_kind(T, "type", "%s expects a string, got %s", fn, type_name(v));
    return "";
}

/* ═══════════════════════════ math ═════════════════════════════════════ */
#define MATH1(name, expr) FN(math_##name) { double x = need_num(T, A0, "math." #name); (void)self; CHECK(T); return v_float(expr); }
MATH1(sqrt, sqrt(x))
MATH1(cbrt, cbrt(x))
MATH1(log2, log2(x))
MATH1(log10, log10(x))
MATH1(sin, sin(x))
MATH1(cos, cos(x))
MATH1(tan, tan(x))
MATH1(asin, asin(x))
MATH1(acos, acos(x))
MATH1(atan, atan(x))
MATH1(sinh, sinh(x))
MATH1(cosh, cosh(x))
MATH1(tanh, tanh(x))
MATH1(exp, exp(x))
MATH1(degrees, x * 180.0 / 3.14159265358979323846)
MATH1(radians, x * 3.14159265358979323846 / 180.0)
FN(math_pow) { double x = need_num(T, A0, "math.pow"), y = need_num(T, A1, "math.pow"); (void)self; CHECK(T); return v_float(pow(x, y)); }
FN(math_atan2) { double y = need_num(T, A0, "math.atan2"), x = need_num(T, A1, "math.atan2"); (void)self; CHECK(T); return v_float(atan2(y, x)); }
FN(math_hypot) { double x = need_num(T, A0, "math.hypot"), y = need_num(T, A1, "math.hypot"); (void)self; CHECK(T); return v_float(hypot(x, y)); }
FN(math_abs) {
    Value v = A0;
    (void)self;
    if (v.t == T_INT) return v_int(v.u.i < 0 ? -v.u.i : v.u.i);
    return v_float(fabs(need_num(T, v, "math.abs")));
}
static Value float_to_int(Ctx *T, double d) {
    if (d != d || fabs(d) >= 9.2233720368547758e18) return rt_error_kind(T, "value", "cannot convert %g to int", d);
    return v_int((int64_t)d);
}
FN(math_floor) { Value v = A0; (void)self; if (v.t == T_INT) return v; { double x = need_num(T, v, "math.floor"); CHECK(T); return float_to_int(T, floor(x)); } }
FN(math_ceil) { Value v = A0; (void)self; if (v.t == T_INT) return v; { double x = need_num(T, v, "math.ceil"); CHECK(T); return float_to_int(T, ceil(x)); } }
FN(math_trunc) { Value v = A0; (void)self; if (v.t == T_INT) return v; { double x = need_num(T, v, "math.trunc"); CHECK(T); return float_to_int(T, trunc(x)); } }
FN(math_round) {
    Value v = A0;
    int64_t n = arg_int(T, a, 1, "digits", 0);
    double x, p, r;
    (void)self;
    CHECK(T);
    if (v.t == T_INT && n >= 0) return v;
    x = need_num(T, v, "math.round");
    CHECK(T);
    p = pow(10.0, (double)n);
    r = x * p;
    {
        double fr = floor(r + 0.5);
        if (fr - r == 0.5 && fmod(fr, 2.0) != 0) fr -= 1;
        r = fr / p;
    }
    if (n > 0) { char buf[64]; snprintf(buf, sizeof buf, "%.*f", (int)n, x); r = strtod(buf, NULL); }
    return v_float(r);
}
FN(math_log) {
    double x = need_num(T, A0, "math.log");
    (void)self;
    CHECK(T);
    if (arg_present(a, 1, "base")) { double b = arg_float(T, a, 1, "base", 2.718281828459045); return v_float(log(x) / log(b)); }
    return v_float(log(x));
}
static int64_t gcd64(int64_t x, int64_t y) { if (x < 0) x = -x; if (y < 0) y = -y; while (y) { int64_t t = x % y; x = y; y = t; } return x; }
FN(math_gcd) { (void)self; return v_int(gcd64(arg_int(T, a, 0, NULL, 0), arg_int(T, a, 1, NULL, 0))); }
FN(math_lcm) {
    int64_t x = arg_int(T, a, 0, NULL, 0), y = arg_int(T, a, 1, NULL, 0), g = gcd64(x, y);
    (void)self;
    if (!g) return v_int(0);
    return v_int((x / g) * y < 0 ? -((x / g) * y) : (x / g) * y);
}
FN(math_factorial) {
    int64_t n = arg_int(T, a, 0, NULL, 0), r = 1, i;
    (void)self;
    CHECK(T);
    if (n < 0) return rt_error_kind(T, "value", "factorial() of a negative number");
    if (n > 20) return rt_error_kind(T, "value", "factorial(%lld) does not fit in a 64-bit int (max 20)", (long long)n);
    for (i = 2; i <= n; i++) r *= i;
    return v_int(r);
}
FN(math_isnan) { double x = need_num(T, A0, "math.isnan"); (void)self; return v_bool(x != x); }
FN(math_isinf) { double x = need_num(T, A0, "math.isinf"); (void)self; return v_bool(isinf(x)); }
FN(math_isclose) {
    double x = need_num(T, A0, "math.isclose"), y = need_num(T, A1, "math.isclose");
    double rt = arg_float(T, a, 2, "rel_tol", 1e-9), at = arg_float(T, a, 3, "abs_tol", 0);
    (void)self;
    return v_bool(fabs(x - y) <= fmax(rt * fmax(fabs(x), fabs(y)), at));
}
FN(math_clamp) {
    Value x = A0, lo = A1, hi = A2;
    int ok;
    (void)self;
    if (value_compare(T, x, lo, &ok) < 0) return lo;
    if (value_compare(T, x, hi, &ok) > 0) return hi;
    return x;
}
FN(math_lerp) { double x = need_num(T, A0, "math.lerp"), y = need_num(T, A1, "math.lerp"), t = need_num(T, A2, "math.lerp"); (void)self; return v_float(x + (y - x) * t); }
FN(math_sign) {
    Value v = A0;
    double x = need_num(T, v, "math.sign");
    (void)self;
    if (v.t == T_INT) return v_int(x > 0 ? 1 : x < 0 ? -1 : 0);
    return v_int(x > 0 ? 1 : x < 0 ? -1 : 0);
}
FN(math_min) { Value f = mk_builtin("min", NULL, v_none()); Slot *s = env_find(T->I->builtins, sym_c("min")); (void)self; (void)f; return call_value(T, s->v, a); }
FN(math_max) { Slot *s = env_find(T->I->builtins, sym_c("max")); (void)self; return call_value(T, s->v, a); }

static void install_math(Interp *I) {
    Module *m = module_new("math");
    module_add(m, "PI", v_float(3.14159265358979323846));
    module_add(m, "E", v_float(2.71828182845904523536));
    module_add(m, "TAU", v_float(6.28318530717958647692));
    module_add(m, "INF", v_float(HUGE_VAL));
    module_add(m, "NAN", v_float(NAN));
    module_add(m, "MAX_INT", v_int(INT64_MAX));
    module_add(m, "MIN_INT", v_int(INT64_MIN));
    module_fn(m, "sqrt", math_sqrt); module_fn(m, "cbrt", math_cbrt); module_fn(m, "pow", math_pow);
    module_fn(m, "abs", math_abs); module_fn(m, "floor", math_floor); module_fn(m, "ceil", math_ceil);
    module_fn(m, "trunc", math_trunc); module_fn(m, "round", math_round); module_fn(m, "log", math_log);
    module_fn(m, "ln", math_log); module_fn(m, "log2", math_log2); module_fn(m, "log10", math_log10);
    module_fn(m, "sin", math_sin); module_fn(m, "cos", math_cos); module_fn(m, "tan", math_tan);
    module_fn(m, "asin", math_asin); module_fn(m, "acos", math_acos); module_fn(m, "atan", math_atan);
    module_fn(m, "atan2", math_atan2); module_fn(m, "sinh", math_sinh); module_fn(m, "cosh", math_cosh);
    module_fn(m, "tanh", math_tanh); module_fn(m, "exp", math_exp); module_fn(m, "hypot", math_hypot);
    module_fn(m, "degrees", math_degrees); module_fn(m, "radians", math_radians);
    module_fn(m, "gcd", math_gcd); module_fn(m, "lcm", math_lcm); module_fn(m, "factorial", math_factorial);
    module_fn(m, "isnan", math_isnan); module_fn(m, "isNan", math_isnan); module_fn(m, "isinf", math_isinf);
    module_fn(m, "isInf", math_isinf); module_fn(m, "isclose", math_isclose); module_fn(m, "isClose", math_isclose);
    module_fn(m, "clamp", math_clamp); module_fn(m, "lerp", math_lerp); module_fn(m, "sign", math_sign);
    module_fn(m, "min", math_min); module_fn(m, "max", math_max);
    env_define(I->builtins, m->name, v_obj(T_MODULE, m), 0);
}

/* ═══════════════════════════ stats ════════════════════════════════════ */
static int nums_of(Ctx *T, Value v, double **out, int64_t *n, int *all_int, const char *fn) {
    Value l = want_list(T, v, fn);
    int64_t i;
    if (T->sig) return -1;
    *n = AS_LIST(l)->len;
    *out = (double *)gc_alloc(sizeof(double) * (size_t)(*n + 1), GC_ATOMIC);
    if (all_int) *all_int = 1;
    for (i = 0; i < *n; i++) {
        Value x = AS_LIST(l)->items[i];
        if (!IS_NUM(x)) { rt_error_kind(T, "type", "%s expects a list of numbers, found %s", fn, type_name(x)); return -1; }
        if (all_int && x.t == T_FLOAT) *all_int = 0;
        (*out)[i] = num_f(x);
    }
    return 0;
}
static double mean_d(double *x, int64_t n) { double s = 0; int64_t i; for (i = 0; i < n; i++) s += x[i]; return s / (double)n; }
static Value num_result(double d, int all_int) {
    if (all_int && d == floor(d) && fabs(d) < 9e15) return v_int((int64_t)d);
    return v_float(d);
}
FN(st_mean) {
    double *x;
    int64_t n;
    int ai;
    (void)self;
    if (nums_of(T, A0, &x, &n, &ai, "stats.mean") < 0) return NONEV;
    if (!n) return rt_error_kind(T, "value", "stats.mean() of an empty list");
    {
        double s = 0;
        int64_t i;
        for (i = 0; i < n; i++) s += x[i];
        if (ai && fmod(s, (double)n) == 0) return v_int((int64_t)(s / (double)n));
        return v_float(s / (double)n);
    }
}
static int cmp_d(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
FN(st_median) {
    double *x;
    int64_t n;
    int ai;
    (void)self;
    if (nums_of(T, A0, &x, &n, &ai, "stats.median") < 0) return NONEV;
    if (!n) return rt_error_kind(T, "value", "stats.median() of an empty list");
    qsort(x, (size_t)n, sizeof(double), cmp_d);
    if (n % 2) return num_result(x[n / 2], ai);
    return v_float((x[n / 2 - 1] + x[n / 2]) / 2.0);
}
FN(st_mode) {
    Value l = want_list(T, A0, "stats.mode"), counts, best = v_none();
    int64_t i, bc = 0;
    (void)self;
    CHECK(T);
    if (!AS_LIST(l)->len) return rt_error_kind(T, "value", "stats.mode() of an empty list");
    counts = map_new();
    for (i = 0; i < AS_LIST(l)->len; i++) {
        Value x = AS_LIST(l)->items[i], c = v_int(0);
        map_get(T, counts, x, &c);
        CHECK(T);
        c.u.i++;
        map_set(T, counts, x, c);
        if (c.u.i > bc) { bc = c.u.i; best = x; }
    }
    return best;
}
static double var_d(double *x, int64_t n, int sample) {
    double m = mean_d(x, n), s = 0;
    int64_t i;
    for (i = 0; i < n; i++) s += (x[i] - m) * (x[i] - m);
    return s / (double)(sample ? n - 1 : n);
}
static Value st_var_impl(Ctx *T, Args *a, int sample, int root, const char *fn) {
    double *x, v;
    int64_t n;
    if (nums_of(T, A0, &x, &n, NULL, fn) < 0) return NONEV;
    if (n < (sample ? 2 : 1)) return rt_error_kind(T, "value", "%s requires at least %d data points", fn, sample ? 2 : 1);
    v = var_d(x, n, sample);
    return v_float(root ? sqrt(v) : v);
}
FN(st_variance) { (void)self; return st_var_impl(T, a, 1, 0, "stats.variance"); }
FN(st_stdev) { (void)self; return st_var_impl(T, a, 1, 1, "stats.stdev"); }
FN(st_pvariance) { (void)self; return st_var_impl(T, a, 0, 0, "stats.pvariance"); }
FN(st_pstdev) { (void)self; return st_var_impl(T, a, 0, 1, "stats.pstdev"); }
FN(st_percentile) {
    Value l = want_list(T, A0, "stats.percentile"), s;
    double p = need_num(T, A1, "stats.percentile");
    int64_t idx;
    Args b;
    Value v[1];
    Slot *so = env_find(T->I->builtins, sym_c("sorted"));
    (void)self;
    CHECK(T);
    if (!AS_LIST(l)->len) return rt_error_kind(T, "value", "stats.percentile() of an empty list");
    memset(&b, 0, sizeof b);
    v[0] = l; b.argc = 1; b.argv = v;
    s = call_value(T, so->v, &b);
    CHECK(T);
    idx = (int64_t)((double)AS_LIST(s)->len * p / 100.0);
    if (idx >= AS_LIST(s)->len) idx = AS_LIST(s)->len - 1;
    if (idx < 0) idx = 0;
    return AS_LIST(s)->items[idx];
}
FN(st_sum) { Slot *s = env_find(T->I->builtins, sym_c("sum")); (void)self; return call_value(T, s->v, a); }
FN(st_min) { Slot *s = env_find(T->I->builtins, sym_c("min")); (void)self; return call_value(T, s->v, a); }
FN(st_max) { Slot *s = env_find(T->I->builtins, sym_c("max")); (void)self; return call_value(T, s->v, a); }
FN(st_range) {
    Value mx = st_max(T, self, a), mn;
    CHECK(T);
    mn = st_min(T, self, a);
    CHECK(T);
    return binop(T, TK_MINUS, mx, mn);
}
FN(st_normalize) {
    double *x, s = 0;
    int64_t n, i;
    Value out;
    (void)self;
    if (nums_of(T, A0, &x, &n, NULL, "stats.normalize") < 0) return NONEV;
    for (i = 0; i < n; i++) s += x[i];
    if (s == 0) return A0;
    out = list_new(n);
    for (i = 0; i < n; i++) list_push(out, v_float(x[i] / s));
    return out;
}
FN(st_minmax) {
    double *x, lo, hi;
    int64_t n, i;
    Value out;
    (void)self;
    if (nums_of(T, A0, &x, &n, NULL, "stats.minmax") < 0) return NONEV;
    out = list_new(n);
    if (!n) return out;
    lo = hi = x[0];
    for (i = 1; i < n; i++) { if (x[i] < lo) lo = x[i]; if (x[i] > hi) hi = x[i]; }
    for (i = 0; i < n; i++) list_push(out, v_float(hi == lo ? 0.0 : (x[i] - lo) / (hi - lo)));
    return out;
}
FN(st_zscore) {
    double *x, m, sd;
    int64_t n, i;
    Value out;
    (void)self;
    if (nums_of(T, A0, &x, &n, NULL, "stats.zscore") < 0) return NONEV;
    out = list_new(n);
    if (n <= 1) { list_push(out, v_float(0)); return out; }
    m = mean_d(x, n);
    sd = sqrt(var_d(x, n, 1));
    for (i = 0; i < n; i++) list_push(out, v_float(sd ? (x[i] - m) / sd : 0.0));
    return out;
}
FN(st_correlation) {
    double *x, *y, mx, my, num = 0, dx = 0, dy = 0;
    int64_t n, m, i;
    (void)self;
    if (nums_of(T, A0, &x, &n, NULL, "stats.correlation") < 0) return NONEV;
    if (nums_of(T, A1, &y, &m, NULL, "stats.correlation") < 0) return NONEV;
    if (m < n) n = m;
    if (n < 2) return v_float(0);
    mx = mean_d(x, n); my = mean_d(y, n);
    for (i = 0; i < n; i++) { num += (x[i] - mx) * (y[i] - my); dx += (x[i] - mx) * (x[i] - mx); dy += (y[i] - my) * (y[i] - my); }
    return v_float(dx * dy > 0 ? num / sqrt(dx * dy) : 0.0);
}
FN(st_covariance) {
    double *x, *y, mx, my, s = 0;
    int64_t n, m, i;
    (void)self;
    if (nums_of(T, A0, &x, &n, NULL, "stats.covariance") < 0) return NONEV;
    if (nums_of(T, A1, &y, &m, NULL, "stats.covariance") < 0) return NONEV;
    if (m < n) n = m;
    if (n < 2) return rt_error_kind(T, "value", "stats.covariance requires at least 2 points");
    mx = mean_d(x, n); my = mean_d(y, n);
    for (i = 0; i < n; i++) s += (x[i] - mx) * (y[i] - my);
    return v_float(s / (double)(n - 1));
}
FN(st_linreg) {
    double *x, *y, mx, my, sxy = 0, sxx = 0, slope, icpt;
    int64_t n, m, i;
    Value out;
    (void)self;
    if (nums_of(T, A0, &x, &n, NULL, "stats.linearRegression") < 0) return NONEV;
    if (nums_of(T, A1, &y, &m, NULL, "stats.linearRegression") < 0) return NONEV;
    if (m < n) n = m;
    if (n < 2) return rt_error_kind(T, "value", "stats.linearRegression requires at least 2 points");
    mx = mean_d(x, n); my = mean_d(y, n);
    for (i = 0; i < n; i++) { sxy += (x[i] - mx) * (y[i] - my); sxx += (x[i] - mx) * (x[i] - mx); }
    slope = sxx ? sxy / sxx : 0;
    icpt = my - slope * mx;
    out = map_new();
    map_set_c(out, "slope", v_float(slope));
    map_set_c(out, "intercept", v_float(icpt));
    return out;
}
static void install_stats(Interp *I) {
    Module *m = module_new("stats");
    module_fn(m, "mean", st_mean); module_fn(m, "average", st_mean); module_fn(m, "median", st_median);
    module_fn(m, "mode", st_mode); module_fn(m, "stdev", st_stdev); module_fn(m, "variance", st_variance);
    module_fn(m, "pstdev", st_pstdev); module_fn(m, "pvariance", st_pvariance); module_fn(m, "percentile", st_percentile);
    module_fn(m, "sum", st_sum); module_fn(m, "min", st_min); module_fn(m, "max", st_max); module_fn(m, "range", st_range);
    module_fn(m, "normalize", st_normalize); module_fn(m, "minmax", st_minmax); module_fn(m, "zscore", st_zscore);
    module_fn(m, "correlation", st_correlation); module_fn(m, "covariance", st_covariance);
    module_fn(m, "linearRegression", st_linreg);
    env_define(I->builtins, m->name, v_obj(T_MODULE, m), 0);
}

/* ═══════════════════════════ rand ═════════════════════════════════════ */
static int64_t rand_range(Interp *I, int64_t lo, int64_t hi) {
    uint64_t span = (uint64_t)(hi - lo) + 1, r;
    if (span == 0) return (int64_t)rng_next(I);
    {
        uint64_t lim = UINT64_MAX - UINT64_MAX % span;
        do r = rng_next(I); while (r >= lim);
    }
    return lo + (int64_t)(r % span);
}
FN(rand_int) {
    int64_t lo = arg_int(T, a, 0, "lo", 0), hi = arg_int(T, a, 1, "hi", 100);
    (void)self;
    CHECK(T);
    if (a->argc == 1) { hi = lo; lo = 0; }
    if (hi < lo) return rt_error_kind(T, "value", "rand.int(lo, hi) needs lo <= hi");
    return v_int(rand_range(T->I, lo, hi));
}
FN(rand_float) {
    double lo = arg_float(T, a, 0, "lo", 0), hi = arg_float(T, a, 1, "hi", 1);
    (void)self;
    return v_float(lo + (hi - lo) * rng_float(T->I));
}
FN(rand_bool) { UNUSED; return v_bool(rng_float(T->I) < arg_float(T, a, 0, "p", 0.5)); }
FN(rand_choice) {
    Value l = want_list(T, A0, "rand.choice");
    (void)self;
    CHECK(T);
    if (!AS_LIST(l)->len) return rt_error_kind(T, "value", "rand.choice() of an empty list");
    return AS_LIST(l)->items[rand_range(T->I, 0, AS_LIST(l)->len - 1)];
}
FN(rand_shuffle) {
    Value l = A0;
    int64_t i;
    (void)self;
    if (l.t != T_LIST) return rt_error_kind(T, "type", "rand.shuffle() expects a list");
    for (i = AS_LIST(l)->len - 1; i > 0; i--) {
        int64_t j = rand_range(T->I, 0, i);
        Value t = AS_LIST(l)->items[i];
        AS_LIST(l)->items[i] = AS_LIST(l)->items[j];
        AS_LIST(l)->items[j] = t;
    }
    return l;
}
FN(rand_sample) {
    Value l = want_list(T, A0, "rand.sample"), c, out;
    int64_t k = arg_int(T, a, 1, "k", 1), i, n;
    (void)self;
    CHECK(T);
    n = AS_LIST(l)->len;
    if (k > n || k < 0) return rt_error_kind(T, "value", "rand.sample(): k=%lld is larger than the list (%lld)", (long long)k, (long long)n);
    c = list_from(AS_LIST(l)->items, n);
    for (i = 0; i < k; i++) {
        int64_t j = rand_range(T->I, i, n - 1);
        Value t = AS_LIST(c)->items[i];
        AS_LIST(c)->items[i] = AS_LIST(c)->items[j];
        AS_LIST(c)->items[j] = t;
    }
    out = list_from(AS_LIST(c)->items, k);
    return out;
}
FN(rand_seed) { (void)self; rng_seed(T->I, (uint64_t)arg_int(T, a, 0, "seed", 0)); return NONEV; }
static Value uuid4(void) {
    unsigned char b[16];
    char hex[33];
    plat_random_bytes(b, 16);
    b[6] = (unsigned char)((b[6] & 0x0F) | 0x40);
    b[8] = (unsigned char)((b[8] & 0x3F) | 0x80);
    whash_hex(b, 16, hex);
    return str_new(hex, 32);
}
FN(rand_uuid) { UNUSED; return uuid4(); }
FN(rand_normal) {
    double mu = arg_float(T, a, 0, "mu", 0), sigma = arg_float(T, a, 1, "sigma", 1), u1, u2;
    (void)self;
    do u1 = rng_float(T->I); while (u1 <= 1e-300);
    u2 = rng_float(T->I);
    return v_float(mu + sigma * sqrt(-2.0 * log(u1)) * cos(2.0 * 3.14159265358979323846 * u2));
}
static void install_rand(Interp *I) {
    Module *m = module_new("rand");
    module_fn(m, "int", rand_int); module_fn(m, "float", rand_float); module_fn(m, "bool", rand_bool);
    module_fn(m, "choice", rand_choice); module_fn(m, "shuffle", rand_shuffle); module_fn(m, "sample", rand_sample);
    module_fn(m, "seed", rand_seed); module_fn(m, "uuid", rand_uuid); module_fn(m, "normal", rand_normal);
    module_fn(m, "gauss", rand_normal); module_fn(m, "random", rand_float);
    env_define(I->builtins, m->name, v_obj(T_MODULE, m), 0);
}

/* ═══════════════════════════ time ═════════════════════════════════════ */
static void to_tm(const plat_tm *p, struct tm *t) {
    memset(t, 0, sizeof *t);
    t->tm_year = p->year - 1900; t->tm_mon = p->mon - 1; t->tm_mday = p->mday;
    t->tm_hour = p->hour; t->tm_min = p->min; t->tm_sec = p->sec; t->tm_wday = p->wday; t->tm_yday = p->yday - 1;
    t->tm_isdst = p->isdst;
}
FN(time_now) { UNUSED; return v_float(plat_time()); }
FN(time_ms) { UNUSED; return v_int((int64_t)(plat_time() * 1000.0)); }
FN(time_mono) { UNUSED; return v_float(plat_monotonic()); }
FN(time_sleep) { Slot *s = env_find(T->I->builtins, sym_c("sleep")); (void)self; return call_value(T, s->v, a); }
static Value fmt_time(Ctx *T, double ts, const char *fmt, int utc) {
    plat_tm p;
    struct tm t;
    char buf[512];
    size_t n;
    if ((utc ? plat_gmtime(ts, &p) : plat_localtime(ts, &p)) < 0) return rt_error_kind(T, "value", "invalid timestamp %g", ts);
    to_tm(&p, &t);
    n = strftime(buf, sizeof buf, fmt, &t);
    return str_new(buf, n);
}
FN(time_format) {
    double ts = arg_float(T, a, 0, "ts", plat_time());
    const char *fmt = arg_str(T, a, 1, "fmt", "%Y-%m-%d %H:%M:%S");
    (void)self;
    CHECK(T);
    return fmt_time(T, ts, fmt, truthy(kwarg(a, "utc")));
}
FN(time_iso) {
    double ts = arg_float(T, a, 0, "ts", plat_time());
    (void)self;
    return fmt_time(T, ts, "%Y-%m-%dT%H:%M:%SZ", 1);
}
static int parse_num_n(const char **s, int maxd, int *out) {
    int v = 0, d = 0;
    while (**s == ' ') (*s)++;
    if (**s == '+' || **s == '-') { /* not for fields */ }
    while (d < maxd && isdigit((unsigned char)**s)) { v = v * 10 + (**s - '0'); (*s)++; d++; }
    if (!d) return -1;
    *out = v;
    return 0;
}
FN(time_parse) {
    const char *s = arg_str(T, a, 0, NULL, ""), *fmt = arg_str(T, a, 1, "fmt", "%Y-%m-%d");
    plat_tm p;
    static const char *mons[] = { "jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec" };
    int utc = 0, tzoff = 0;
    (void)self;
    CHECK(T);
    memset(&p, 0, sizeof p);
    p.year = 1970; p.mon = 1; p.mday = 1;
    while (*fmt) {
        if (*fmt == '%' && fmt[1]) {
            int v = 0, r = 0;
            char c = fmt[1];
            fmt += 2;
            switch (c) {
            case 'Y': r = parse_num_n(&s, 4, &v); p.year = v; break;
            case 'y': r = parse_num_n(&s, 2, &v); p.year = v < 69 ? 2000 + v : 1900 + v; break;
            case 'm': r = parse_num_n(&s, 2, &v); p.mon = v; break;
            case 'd': r = parse_num_n(&s, 2, &v); p.mday = v; break;
            case 'H': r = parse_num_n(&s, 2, &v); p.hour = v; break;
            case 'M': r = parse_num_n(&s, 2, &v); p.min = v; break;
            case 'S': r = parse_num_n(&s, 2, &v); p.sec = v; break;
            case 'f': { while (isdigit((unsigned char)*s)) s++; break; }
            case 'b': case 'B': {
                int k;
                r = -1;
                for (k = 0; k < 12; k++) if (!strncmp(s, mons[k], 3) || (tolower((unsigned char)s[0]) == mons[k][0] && tolower((unsigned char)s[1]) == mons[k][1] && tolower((unsigned char)s[2]) == mons[k][2])) { p.mon = k + 1; r = 0; break; }
                while (isalpha((unsigned char)*s)) s++;
                break;
            }
            case 'z': {
                if (*s == 'Z') { utc = 1; s++; break; }
                if (*s == '+' || *s == '-') {
                    int sign = *s == '-' ? -1 : 1, hh = 0, mm = 0;
                    s++;
                    parse_num_n(&s, 2, &hh);
                    if (*s == ':') s++;
                    parse_num_n(&s, 2, &mm);
                    tzoff = sign * (hh * 3600 + mm * 60);
                    utc = 1;
                }
                break;
            }
            case '%': if (*s == '%') s++; else r = -1; break;
            default: r = -1;
            }
            if (r < 0) return rt_error_kind(T, "value", "time.parse: \"%s\" does not match format", arg_str(T, a, 0, NULL, ""));
        } else {
            if (*s != *fmt) return rt_error_kind(T, "value", "time.parse: \"%s\" does not match format", arg_str(T, a, 0, NULL, ""));
            s++; fmt++;
        }
    }
    if (utc) {
        /* days from civil */
        int64_t y = p.year - (p.mon <= 2), era = (y >= 0 ? y : y - 399) / 400;
        int64_t yoe = y - era * 400, mp = (p.mon + 9) % 12, doy = (153 * mp + 2) / 5 + p.mday - 1;
        int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy, days = era * 146097 + doe - 719468;
        return v_float((double)(days * 86400 + p.hour * 3600 + p.min * 60 + p.sec - tzoff));
    }
    return v_float(plat_mktime_local(&p));
}
static Value now_field(int which) {
    plat_tm p;
    plat_localtime(plat_time(), &p);
    switch (which) {
    case 0: return v_int(p.year); case 1: return v_int(p.mon); case 2: return v_int(p.mday);
    case 3: return v_int(p.hour); case 4: return v_int(p.min); case 5: return v_int(p.sec); default: return v_int(p.wday);
    }
}
FN(time_year) { UNUSED; return now_field(0); }
FN(time_month) { UNUSED; return now_field(1); }
FN(time_day) { UNUSED; return now_field(2); }
FN(time_hour) { UNUSED; return now_field(3); }
FN(time_minute) { UNUSED; return now_field(4); }
FN(time_second) { UNUSED; return now_field(5); }
FN(time_weekday) { UNUSED; return now_field(6); }
FN(time_today) { UNUSED; return fmt_time(T, plat_time(), "%Y-%m-%d", 0); }
FN(time_since) { double t0 = arg_float(T, a, 0, NULL, 0); (void)self; return v_float(plat_time() - t0); }
static void install_time(Interp *I) {
    Module *m = module_new("time");
    module_fn(m, "now", time_now); module_fn(m, "ms", time_ms); module_fn(m, "millis", time_ms);
    module_fn(m, "monotonic", time_mono); module_fn(m, "sleep", time_sleep); module_fn(m, "format", time_format);
    module_fn(m, "iso", time_iso); module_fn(m, "parse", time_parse); module_fn(m, "today", time_today);
    module_fn(m, "year", time_year); module_fn(m, "month", time_month); module_fn(m, "day", time_day);
    module_fn(m, "hour", time_hour); module_fn(m, "minute", time_minute); module_fn(m, "second", time_second);
    module_fn(m, "weekday", time_weekday); module_fn(m, "since", time_since);
    env_define(I->builtins, m->name, v_obj(T_MODULE, m), 0);
}

/* ═══════════════════════════ os ═══════════════════════════════════════ */
FN(os_env) {
    const char *k = need_str(T, A0, "os.env");
    char *v;
    (void)self;
    CHECK(T);
    if (policy_check(T, "env", k) < 0) return NONEV;
    v = plat_getenv_dup(k);
    if (!v) {
        if (arg_present(a, 1, "default")) return argn(a, 1, "default");
        return str_c("");
    }
    {
        Value r = str_c(v);
        free(v);
        return r;
    }
}
FN(os_getenv) {
    const char *k = need_str(T, A0, "os.getenv");
    char *v;
    (void)self;
    CHECK(T);
    if (policy_check(T, "env", k) < 0) return NONEV;
    v = plat_getenv_dup(k);
    if (!v) return NONEV;
    { Value r = str_c(v); free(v); return r; }
}
FN(os_setenv) {
    const char *k = need_str(T, A0, "os.setenv");
    Value v = to_str(T, A1);
    (void)self;
    CHECK(T);
    if (policy_check(T, "env", k) < 0) return NONEV;
    plat_setenv(k, AS_STR(v)->data);
    return NONEV;
}
FN(os_cwd) { char *c = plat_getcwd(); Value r = str_c(c); UNUSED; free(c); return r; }
FN(os_chdir) {
    const char *p = need_str(T, A0, "os.chdir");
    (void)self;
    CHECK(T);
    if (policy_path(T, p, 0) < 0) return NONEV;
    if (plat_chdir(p) < 0) return rt_error_kind(T, "io", "cannot change directory to '%s'", p);
    return NONEV;
}
FN(os_args) {
    UNUSED;
    if (AS_LIST(T->I->argv)->len <= 1) return list_new(0);
    return list_from(AS_LIST(T->I->argv)->items + 1, AS_LIST(T->I->argv)->len - 1);
}
FN(os_exit) { (void)self; T->sig = SIG_EXIT; T->sigval = v_int(arg_int(T, a, 0, "code", 0)); return NONEV; }
FN(os_pid) { UNUSED; return v_int(plat_pid()); }
FN(os_platform) {
    UNUSED;
#ifdef _WIN32
    return str_c("win32");
#elif defined(__APPLE__) && defined(WAKA_NO_PROCESSES)
    return str_c("ios");
#elif defined(__APPLE__)
    return str_c("darwin");
#elif defined(__ANDROID__)
    return str_c("android");
#else
    return str_c("linux");
#endif
}
FN(os_arch) {
    UNUSED;
#if defined(__aarch64__) || defined(_M_ARM64)
    return str_c("arm64");
#elif defined(__x86_64__) || defined(_M_X64)
    return str_c("x86_64");
#elif defined(__i386__) || defined(_M_IX86)
    return str_c("x86");
#else
    return str_c("unknown");
#endif
}
FN(os_hostname) { char *h = plat_hostname(); Value r = str_c(h); UNUSED; free(h); return r; }
FN(os_username) { char *h = plat_username(); Value r = str_c(h); UNUSED; free(h); return r; }
FN(os_cpus) { UNUSED; return v_int(plat_cpu_count()); }
FN(os_tempdir) { char *h = plat_temp_dir(); Value r = str_c(h); UNUSED; free(h); return r; }
FN(os_sep) { char s[2]; UNUSED; s[0] = PLAT_SEP; s[1] = 0; return str_c(s); }
static void install_os(Interp *I) {
    Module *m = module_new("os");
    module_fn(m, "env", os_env); module_fn(m, "getenv", os_getenv); module_fn(m, "setenv", os_setenv);
    module_fn(m, "cwd", os_cwd); module_fn(m, "chdir", os_chdir); module_fn(m, "args", os_args);
    module_fn(m, "exit", os_exit); module_fn(m, "pid", os_pid); module_fn(m, "platform", os_platform);
    module_fn(m, "arch", os_arch); module_fn(m, "hostname", os_hostname); module_fn(m, "username", os_username);
    module_fn(m, "cpuCount", os_cpus); module_fn(m, "tempDir", os_tempdir); module_fn(m, "sep", os_sep);
    env_define(I->builtins, m->name, v_obj(T_MODULE, m), 0);
}

/* ═══════════════════════════ files ════════════════════════════════════ */
char *read_text_file(Ctx *T, const char *path, size_t *len) {
    char *s;
    if (policy_path(T, path, 0) < 0) return NULL;
    s = plat_read_file(path, len);
    if (!s) {
        if (plat_isdir(path)) rt_error_kind(T, "io", "'%s' is a directory, not a file", path);
        else if (!plat_exists(path)) rt_error_kind(T, "io", "file not found: '%s'", path);
        else rt_error_kind(T, "io", "cannot read file '%s'", path);
    }
    return s;
}
static Value str_take(char *s, size_t n) { Value v = str_new(s, n); free(s); return v; }
static const char *path_arg(Ctx *T, Args *a, int i, const char *fn) {
    Value v = argn(a, i, NULL);
    if (v.t != T_STR) { rt_error_kind(T, "type", "%s expects a path string, got %s", fn, type_name(v)); return NULL; }
    return AS_STR(v)->data;
}
FN(file_read) {
    const char *p = path_arg(T, a, 0, "file.read");
    size_t n;
    char *s;
    (void)self;
    if (!p) return NONEV;
    s = read_text_file(T, p, &n);
    if (!s) return NONEV;
    if (n >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) { Value v = str_new(s + 3, n - 3); free(s); return v; }
    return str_take(s, n);
}
static Value write_impl(Ctx *T, Args *a, int append, const char *fn) {
    const char *p = path_arg(T, a, 0, fn);
    Value c;
    if (!p) return NONEV;
    c = A1;
    if (c.t != T_STR) {
        if (c.t == T_LIST) {
            /* list of byte values */
            SB sb;
            int64_t i;
            int bytes = 1;
            for (i = 0; i < AS_LIST(c)->len; i++) if (AS_LIST(c)->items[i].t != T_INT) { bytes = 0; break; }
            if (bytes) {
                sb_init(&sb);
                for (i = 0; i < AS_LIST(c)->len; i++) sb_putc(&sb, (char)AS_LIST(c)->items[i].u.i);
                if (policy_path(T, p, 1) < 0) { sb_free(&sb); return NONEV; }
                if (plat_write_file(p, sb.buf ? sb.buf : "", sb.len, append) < 0) { sb_free(&sb); return rt_error_kind(T, "io", "cannot write file '%s'", p); }
                sb_free(&sb);
                return NONEV;
            }
        }
        c = to_str(T, c);
    }
    if (policy_path(T, p, 1) < 0) return NONEV;
    if (plat_write_file(p, AS_STR(c)->data, (size_t)AS_STR(c)->len, append) < 0) return rt_error_kind(T, "io", "cannot write file '%s'", p);
    return NONEV;
}
FN(file_write) { (void)self; return write_impl(T, a, 0, "file.write"); }
FN(file_append) { (void)self; return write_impl(T, a, 1, "file.append"); }
FN(file_exists) { const char *p = path_arg(T, a, 0, "file.exists"); (void)self; if (!p) return NONEV; if (policy_path(T, p, 0) < 0) return NONEV; return v_bool(plat_exists(p)); }
FN(file_isdir) { const char *p = path_arg(T, a, 0, "file.isdir"); (void)self; if (!p) return NONEV; if (policy_path(T, p, 0) < 0) return NONEV; return v_bool(plat_isdir(p)); }
FN(file_isfile) { const char *p = path_arg(T, a, 0, "file.isfile"); (void)self; if (!p) return NONEV; if (policy_path(T, p, 0) < 0) return NONEV; return v_bool(plat_isfile(p)); }
FN(file_lines) {
    Value s = file_read(T, self, a);
    int found;
    Args z;
    CHECK(T);
    memset(&z, 0, sizeof z);
    return builtin_method(T, s, sym_c("lines"), &z, &found);
}
FN(file_eachLine) {
    Value lines = file_lines(T, self, a), fn = A1;
    int64_t i;
    CHECK(T);
    for (i = 0; i < AS_LIST(lines)->len; i++) { call1(T, fn, AS_LIST(lines)->items[i]); CHECK(T); }
    return NONEV;
}
FN(file_bytes) {
    const char *p = path_arg(T, a, 0, "file.bytes");
    size_t n, i;
    char *s;
    Value out;
    (void)self;
    if (!p) return NONEV;
    s = read_text_file(T, p, &n);
    if (!s) return NONEV;
    out = list_new((int64_t)n);
    for (i = 0; i < n; i++) list_push(out, v_int((unsigned char)s[i]));
    free(s);
    return out;
}
FN(file_remove) {
    const char *p = path_arg(T, a, 0, "file.remove");
    (void)self;
    if (!p) return NONEV;
    if (policy_path(T, p, 1) < 0) return NONEV;
    if (plat_remove(p) < 0) return rt_error_kind(T, "io", "cannot remove '%s'", p);
    return NONEV;
}
FN(file_rename) {
    const char *p = path_arg(T, a, 0, "file.rename"), *q = path_arg(T, a, 1, "file.rename");
    (void)self;
    if (!p || !q) return NONEV;
    if (policy_path(T, p, 1) < 0 || policy_path(T, q, 1) < 0) return NONEV;
    if (plat_rename(p, q) < 0) return rt_error_kind(T, "io", "cannot rename '%s' to '%s'", p, q);
    return NONEV;
}
FN(file_copy) {
    const char *p = path_arg(T, a, 0, "file.copy"), *q = path_arg(T, a, 1, "file.copy");
    size_t n;
    char *s;
    (void)self;
    if (!p || !q) return NONEV;
    if (policy_path(T, q, 1) < 0) return NONEV;
    s = read_text_file(T, p, &n);
    if (!s) return NONEV;
    if (plat_write_file(q, s, n, 0) < 0) { free(s); return rt_error_kind(T, "io", "cannot write '%s'", q); }
    free(s);
    return NONEV;
}
FN(file_size) {
    const char *p = path_arg(T, a, 0, "file.size");
    int64_t s;
    (void)self;
    if (!p) return NONEV;
    if (policy_path(T, p, 0) < 0) return NONEV;
    s = plat_filesize(p);
    if (s < 0) return rt_error_kind(T, "io", "file not found: '%s'", p);
    return v_int(s);
}
FN(file_mtime) {
    const char *p = path_arg(T, a, 0, "file.mtime");
    (void)self;
    if (!p) return NONEV;
    if (policy_path(T, p, 0) < 0) return NONEV;
    return v_float(plat_mtime(p));
}
FN(file_mkdir) {
    const char *p = path_arg(T, a, 0, "file.mkdir");
    (void)self;
    if (!p) return NONEV;
    if (policy_path(T, p, 1) < 0) return NONEV;
    if (plat_mkdirs(p) < 0) return rt_error_kind(T, "io", "cannot create directory '%s'", p);
    return NONEV;
}
FN(file_ls) {
    const char *p = a->argc ? path_arg(T, a, 0, "file.ls") : ".";
    int n, i;
    char **names;
    Value out;
    (void)self;
    if (!p) return NONEV;
    if (policy_path(T, p, 0) < 0) return NONEV;
    names = plat_listdir(p, &n);
    if (!names) {
        if (!plat_isdir(p)) return rt_error_kind(T, "io", "not a directory: '%s'", p);
        return list_new(0);
    }
    out = list_new(n);
    for (i = 0; i < n; i++) { list_push(out, str_c(names[i])); free(names[i]); }
    free(names);
    return out;
}
static void walk(Ctx *T, const char *dir, const char *rel, Value out, int depth) {
    int n, i;
    char **names;
    if (depth > 64) return;
    names = plat_listdir(dir, &n);
    if (!names) return;
    for (i = 0; i < n; i++) {
        SB full, r;
        sb_init(&full); sb_init(&r);
        sb_puts(&full, dir); sb_putc(&full, PLAT_SEP); sb_puts(&full, names[i]);
        if (*rel) { sb_puts(&r, rel); sb_putc(&r, '/'); }
        sb_puts(&r, names[i]);
        if (plat_isdir(full.buf)) walk(T, full.buf, r.buf, out, depth + 1);
        else list_push(out, str_c(r.buf));
        sb_free(&full); sb_free(&r);
        free(names[i]);
    }
    free(names);
}
FN(file_walk) {
    const char *p = a->argc ? path_arg(T, a, 0, "file.walk") : ".";
    Value out = list_new(16);
    (void)self;
    if (!p) return NONEV;
    if (policy_path(T, p, 0) < 0) return NONEV;
    walk(T, p, "", out, 0);
    return out;
}
static int glob_match(const char *pat, const char *s) {
    if (!*pat) return !*s;
    if (*pat == '*') {
        if (pat[1] == '*') { /* ** matches across separators */
            const char *rest = pat + 2;
            if (*rest == '/') rest++;
            for (;; s++) { if (glob_match(rest, s)) return 1; if (!*s) return 0; }
        }
        for (;; s++) { if (glob_match(pat + 1, s)) return 1; if (!*s || *s == '/') return 0; }
    }
    if (!*s) return 0;
    if (*pat == '?' && *s != '/') return glob_match(pat + 1, s + 1);
    if (*pat == *s) return glob_match(pat + 1, s + 1);
    return 0;
}
FN(file_glob) {
    const char *pat = arg_str(T, a, 0, NULL, "*"), *dir = arg_str(T, a, 1, "dir", ".");
    Value all = list_new(16), out = list_new(16);
    int64_t i;
    (void)self;
    CHECK(T);
    if (policy_path(T, dir, 0) < 0) return NONEV;
    walk(T, dir, "", all, 0);
    for (i = 0; i < AS_LIST(all)->len; i++) if (glob_match(pat, AS_STR(AS_LIST(all)->items[i])->data)) list_push(out, AS_LIST(all)->items[i]);
    return out;
}
FN(file_join) {
    SB sb;
    int i;
    (void)self;
    sb_init(&sb);
    for (i = 0; i < a->argc; i++) {
        Value s = to_str(T, a->argv[i]);
        const char *p = AS_STR(s)->data;
        if (plat_is_abs(p) || i == 0) { sb.len = 0; sb_puts(&sb, p); continue; }
        if (sb.len && sb.buf[sb.len - 1] != '/' && sb.buf[sb.len - 1] != '\\') sb_putc(&sb, PLAT_SEP);
        sb_puts(&sb, p);
    }
    return str_from_sb(&sb);
}
FN(file_basename) { const char *p = path_arg(T, a, 0, "file.basename"); (void)self; if (!p) return NONEV; return str_c(path_basename(p)); }
FN(file_dirname) {
    const char *p = path_arg(T, a, 0, "file.dirname"), *b;
    (void)self;
    if (!p) return NONEV;
    b = path_basename(p);
    if (b == p) return str_c("");
    if (b - p == 1) return str_new(p, 1);
    return str_new(p, (size_t)(b - p - 1));
}
FN(file_ext) {
    const char *p = path_arg(T, a, 0, "file.ext"), *b, *d;
    (void)self;
    if (!p) return NONEV;
    b = path_basename(p);
    d = strrchr(b, '.');
    if (!d || d == b) return str_c("");
    return str_c(d);
}
FN(file_abspath) { const char *p = path_arg(T, a, 0, "file.abspath"); char *r; (void)self; if (!p) return NONEV; r = plat_realpath(p); return str_take(r, strlen(r)); }

/* file handles */
typedef struct FileH { FILE *f; int closed; } FileH;
static void fh_fin(void *p) { FileH *h = (FileH *)p; if (h->f && !h->closed) fclose(h->f); free(h); }
static Value fh_getattr(Ctx *T, Value self, Sym *name, int *found);
static const NativeType FILE_T = { "File", fh_getattr, fh_fin, NULL };
static FileH *fh_of(Ctx *T, Value self) {
    FileH *h = (FileH *)AS_NATIVE(self)->ptr;
    if (!h || h->closed) { rt_error_kind(T, "io", "file is closed"); return NULL; }
    return h;
}
FN(fh_read) {
    FileH *h = fh_of(T, self);
    SB sb;
    char buf[8192];
    size_t n;
    (void)a;
    if (!h) return NONEV;
    sb_init(&sb);
    while ((n = fread(buf, 1, sizeof buf, h->f)) > 0) sb_put(&sb, buf, n);
    return str_from_sb(&sb);
}
FN(fh_readLine) {
    FileH *h = fh_of(T, self);
    SB sb;
    int c;
    (void)a;
    if (!h) return NONEV;
    sb_init(&sb);
    while ((c = fgetc(h->f)) != EOF && c != '\n') sb_putc(&sb, (char)c);
    if (c == EOF && sb.len == 0) { sb_free(&sb); return NONEV; }
    if (sb.len && sb.buf[sb.len - 1] == '\r') sb.len--;
    return str_from_sb(&sb);
}
FN(fh_write) {
    FileH *h = fh_of(T, self);
    Value s;
    if (!h) return NONEV;
    s = to_str(T, A0);
    fwrite(AS_STR(s)->data, 1, (size_t)AS_STR(s)->len, h->f);
    return NONEV;
}
FN(fh_close) { FileH *h = (FileH *)AS_NATIVE(self)->ptr; (void)T; (void)a; if (h && !h->closed) { fclose(h->f); h->closed = 1; } return NONEV; }
FN(fh_flush) { FileH *h = fh_of(T, self); (void)a; if (h) fflush(h->f); return NONEV; }
FN(fh_lines) {
    Value s = fh_read(T, self, a);
    int found;
    Args z;
    CHECK(T);
    memset(&z, 0, sizeof z);
    return builtin_method(T, s, sym_c("lines"), &z, &found);
}
static Value fh_getattr(Ctx *T, Value self, Sym *name, int *found) {
    static const struct { const char *n; BuiltinFn f; } tab[] = {
        {"read", fh_read}, {"readLine", fh_readLine}, {"readline", fh_readLine}, {"write", fh_write},
        {"close", fh_close}, {"flush", fh_flush}, {"lines", fh_lines}, {NULL, NULL}
    };
    int i;
    (void)T;
    for (i = 0; tab[i].n; i++) if (!strcmp(tab[i].n, name->name)) { *found = 1; return mk_builtin_sym(name, tab[i].f, self); }
    *found = 0;
    return NONEV;
}
FN(file_open) {
    const char *p = path_arg(T, a, 0, "file.open"), *mode = arg_str(T, a, 1, "mode", "r");
    char m[8];
    FILE *f;
    FileH *h;
    (void)self;
    if (!p) return NONEV;
    if (policy_path(T, p, strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')) < 0) return NONEV;
    snprintf(m, sizeof m, "%s%s", mode, strchr(mode, 'b') ? "" : "b");
    f = plat_fopen(p, m);
    if (!f) return rt_error_kind(T, "io", "cannot open '%s' (mode %s)", p, mode);
    h = (FileH *)calloc(1, sizeof *h);
    h->f = f;
    return native_new(&FILE_T, h);
}
Value file_handle_lines(Ctx *T, Value v, int *handled) {
    *handled = 0;
    if (v.t == T_NATIVE && AS_NATIVE(v)->type == &FILE_T) { Args z; memset(&z, 0, sizeof z); *handled = 1; return fh_lines(T, v, &z); }
    return NONEV;
}

FN(fs_args) { UNUSED; return list_from(AS_LIST(T->I->argv)->items, AS_LIST(T->I->argv)->len); }

static void install_file(Interp *I) {
    Module *m = module_new("file"), *fs = module_new("fs");
    module_fn(m, "read", file_read); module_fn(m, "write", file_write); module_fn(m, "append", file_append);
    module_fn(m, "exists", file_exists); module_fn(m, "lines", file_lines); module_fn(m, "eachLine", file_eachLine);
    module_fn(m, "bytes", file_bytes); module_fn(m, "remove", file_remove); module_fn(m, "delete", file_remove);
    module_fn(m, "rename", file_rename); module_fn(m, "move", file_rename); module_fn(m, "copy", file_copy);
    module_fn(m, "size", file_size); module_fn(m, "mtime", file_mtime); module_fn(m, "mkdir", file_mkdir);
    module_fn(m, "ls", file_ls); module_fn(m, "list", file_ls); module_fn(m, "walk", file_walk); module_fn(m, "glob", file_glob);
    module_fn(m, "isdir", file_isdir); module_fn(m, "isDir", file_isdir); module_fn(m, "isfile", file_isfile);
    module_fn(m, "isFile", file_isfile); module_fn(m, "join", file_join); module_fn(m, "basename", file_basename);
    module_fn(m, "dirname", file_dirname); module_fn(m, "ext", file_ext); module_fn(m, "abspath", file_abspath);
    module_fn(m, "open", file_open);
    env_define(I->builtins, m->name, v_obj(T_MODULE, m), 0);
    module_fn(fs, "read", file_read); module_fn(fs, "write", file_write); module_fn(fs, "exists", file_exists);
    module_fn(fs, "append", file_append); module_fn(fs, "args", fs_args); module_fn(fs, "ls", file_ls);
    module_fn(fs, "mkdir", file_mkdir); module_fn(fs, "remove", file_remove);
    env_define(I->builtins, fs->name, v_obj(T_MODULE, fs), 0);
}

/* ═══════════════════════════ json ═════════════════════════════════════ */
void json_escape(SB *sb, const char *s, size_t n) {
    size_t i;
    if (n == (size_t)-1) n = strlen(s);
    sb_putc(sb, '"');
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"': sb_puts(sb, "\\\""); break;
        case '\\': sb_puts(sb, "\\\\"); break;
        case '\n': sb_puts(sb, "\\n"); break;
        case '\r': sb_puts(sb, "\\r"); break;
        case '\t': sb_puts(sb, "\\t"); break;
        case '\b': sb_puts(sb, "\\b"); break;
        case '\f': sb_puts(sb, "\\f"); break;
        default:
            if (c < 0x20 || c == 0x7f) sb_printf(sb, "\\u%04x", c);
            else sb_putc(sb, (char)c);
        }
    }
    sb_putc(sb, '"');
}

static void json_indent(SB *sb, int indent, int depth) {
    int i;
    sb_putc(sb, '\n');
    for (i = 0; i < indent * depth; i++) sb_putc(sb, ' ');
}

void json_write(Ctx *T, Value v, SB *sb, int indent, int depth, int sort_keys) {
    if (depth > 200) { rt_error_kind(T, "value", "json: value nested too deeply (cycle?)"); return; }
    switch (v.t) {
    case T_NONE: sb_puts(sb, "null"); return;
    case T_BOOL: sb_puts(sb, v.u.i ? "true" : "false"); return;
    case T_INT: sb_printf(sb, "%lld", (long long)v.u.i); return;
    case T_FLOAT:
        if (v.u.f != v.u.f) sb_puts(sb, "NaN");
        else if (v.u.f == HUGE_VAL) sb_puts(sb, "Infinity");
        else if (v.u.f == -HUGE_VAL) sb_puts(sb, "-Infinity");
        else fmt_float(v.u.f, sb);
        return;
    case T_STR: json_escape(sb, AS_STR(v)->data, (size_t)AS_STR(v)->len); return;
    case T_SOME: case T_OK: case T_ERR: json_write(T, AS_BOX(v)->v, sb, indent, depth, sort_keys); return;
    case T_DUAL: fmt_float(AS_DUAL(v)->val, sb); return;
    case T_LIST: case T_TUPLE: case T_RANGE: case T_TENSOR: {
        Value l = v.t == T_LIST ? v : iter_to_list(T, v);
        int64_t i;
        if (T->sig) return;
        if (AS_LIST(l)->len == 0) { sb_puts(sb, "[]"); return; }
        sb_putc(sb, '[');
        for (i = 0; i < AS_LIST(l)->len; i++) {
            if (i) sb_putc(sb, ',');
            if (indent > 0) json_indent(sb, indent, depth + 1);
            else if (i && indent == 0) sb_putc(sb, ' ');
            json_write(T, AS_LIST(l)->items[i], sb, indent, depth + 1, sort_keys);
            if (T->sig) return;
        }
        if (indent > 0) json_indent(sb, indent, depth);
        sb_putc(sb, ']');
        return;
    }
    case T_MAP: case T_INST: {
        Value keys = list_new(8), vals = list_new(8), k, x;
        int64_t i, pos = 0;
        if (v.t == T_MAP) while (map_iter(v, &pos, &k, &x)) { list_push(keys, k); list_push(vals, x); }
        else {
            Inst *in = AS_INST(v);
            int f;
            if (in->cls->flags & CLS_VARIANT) {
                Value val = v_none();
                int has = 0;
                for (f = 0; f < in->n; f++) if (in->fields[f].name == S_value) { val = in->fields[f].v; has = 1; }
                if (!has) { json_escape(sb, in->cls->name->name, (size_t)-1); return; }
                list_push(keys, str_c("variant")); list_push(vals, in->cls->name->str);
                list_push(keys, str_c("value")); list_push(vals, val);
            } else {
                for (f = 0; f < in->n; f++) {
                    if (in->fields[f].name->name[0] == '_' && in->fields[f].name->name[1] == '_') continue;
                    list_push(keys, in->fields[f].name->str);
                    list_push(vals, in->fields[f].v);
                }
            }
        }
        if (sort_keys) {
            /* insertion sort of indices by key string */
            int64_t n = AS_LIST(keys)->len, a2, b2;
            for (a2 = 1; a2 < n; a2++) {
                for (b2 = a2; b2 > 0; b2--) {
                    Value ka = to_str(T, AS_LIST(keys)->items[b2 - 1]), kb = to_str(T, AS_LIST(keys)->items[b2]);
                    if (strcmp(AS_STR(ka)->data, AS_STR(kb)->data) <= 0) break;
                    { Value t = AS_LIST(keys)->items[b2]; AS_LIST(keys)->items[b2] = AS_LIST(keys)->items[b2 - 1]; AS_LIST(keys)->items[b2 - 1] = t; }
                    { Value t = AS_LIST(vals)->items[b2]; AS_LIST(vals)->items[b2] = AS_LIST(vals)->items[b2 - 1]; AS_LIST(vals)->items[b2 - 1] = t; }
                }
            }
        }
        if (AS_LIST(keys)->len == 0) { sb_puts(sb, "{}"); return; }
        sb_putc(sb, '{');
        for (i = 0; i < AS_LIST(keys)->len; i++) {
            Value key = AS_LIST(keys)->items[i];
            if (i) sb_putc(sb, ',');
            if (indent > 0) json_indent(sb, indent, depth + 1);
            else if (i && indent == 0) sb_putc(sb, ' ');
            if (key.t == T_STR) json_escape(sb, AS_STR(key)->data, (size_t)AS_STR(key)->len);
            else if (key.t == T_INT || key.t == T_FLOAT || key.t == T_BOOL || key.t == T_NONE) {
                SB ks;
                sb_init(&ks);
                if (key.t == T_NONE) sb_puts(&ks, "null"); else value_str(T, key, &ks);
                json_escape(sb, ks.buf, ks.len);
                sb_free(&ks);
            } else { rt_error_kind(T, "type", "json: map keys must be strings or numbers, not %s", type_name(key)); return; }
            sb_puts(sb, indent == -1 ? ":" : ": ");
            json_write(T, AS_LIST(vals)->items[i], sb, indent, depth + 1, sort_keys);
            if (T->sig) return;
        }
        if (indent > 0) json_indent(sb, indent, depth);
        sb_putc(sb, '}');
        return;
    }
    default: {
        int h = 0;
        if (v.t == T_NATIVE) {
            Value l = ffi_iter_list(T, v, &h);
            if (h && !T->sig) { json_write(T, l, sb, indent, depth, sort_keys); return; }
        }
        rt_error_kind(T, "type", "json: values of type %s are not JSON serializable", type_name(v));
    }
    }
}

typedef struct JP { Ctx *T; const char *s; size_t n, i; int depth; } JP;
static void jp_ws(JP *p) { while (p->i < p->n && (p->s[p->i] == ' ' || p->s[p->i] == '\t' || p->s[p->i] == '\n' || p->s[p->i] == '\r')) p->i++; }
static Value jp_fail(JP *p, const char *what) {
    int line = 1, col = 1;
    size_t k;
    for (k = 0; k < p->i && k < p->n; k++) { if (p->s[k] == '\n') { line++; col = 1; } else col++; }
    return rt_error_kind(p->T, "value", "json.parse: %s at line %d column %d", what, line, col);
}
static Value jp_value(JP *p);
static int jp_hex4(JP *p, uint32_t *out) {
    uint32_t v = 0;
    int k;
    if (p->i + 4 > p->n) return -1;
    for (k = 0; k < 4; k++) {
        char c = p->s[p->i + (size_t)k];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
        else return -1;
    }
    p->i += 4;
    *out = v;
    return 0;
}
static Value jp_string(JP *p) {
    SB sb;
    p->i++;
    sb_init(&sb);
    while (p->i < p->n && p->s[p->i] != '"') {
        char c = p->s[p->i++];
        if (c == '\\') {
            char e;
            if (p->i >= p->n) break;
            e = p->s[p->i++];
            switch (e) {
            case 'n': sb_putc(&sb, '\n'); break; case 't': sb_putc(&sb, '\t'); break; case 'r': sb_putc(&sb, '\r'); break;
            case 'b': sb_putc(&sb, '\b'); break; case 'f': sb_putc(&sb, '\f'); break; case '/': sb_putc(&sb, '/'); break;
            case '\\': sb_putc(&sb, '\\'); break; case '"': sb_putc(&sb, '"'); break;
            case 'u': {
                uint32_t cp, lo;
                if (jp_hex4(p, &cp) < 0) { sb_free(&sb); return jp_fail(p, "invalid \\u escape"); }
                if (cp >= 0xD800 && cp < 0xDC00 && p->i + 6 <= p->n && p->s[p->i] == '\\' && p->s[p->i + 1] == 'u') {
                    p->i += 2;
                    if (jp_hex4(p, &lo) == 0 && lo >= 0xDC00 && lo < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                wk_put_utf8(&sb, cp);
                break;
            }
            default: sb_free(&sb); return jp_fail(p, "invalid escape in string");
            }
        } else sb_putc(&sb, c);
    }
    if (p->i >= p->n) { sb_free(&sb); return jp_fail(p, "unterminated string"); }
    p->i++;
    return str_from_sb(&sb);
}
static Value jp_value(JP *p) {
    char c;
    jp_ws(p);
    if (p->i >= p->n) return jp_fail(p, "unexpected end of input");
    if (++p->depth > 500) return jp_fail(p, "nested too deeply");
    c = p->s[p->i];
    if (c == '{') {
        Value m = map_new();
        p->i++;
        jp_ws(p);
        if (p->i < p->n && p->s[p->i] == '}') { p->i++; p->depth--; return m; }
        for (;;) {
            Value k, v;
            jp_ws(p);
            if (p->i >= p->n || p->s[p->i] != '"') return jp_fail(p, "expected a string key");
            k = jp_string(p);
            if (p->T->sig) return NONEV;
            jp_ws(p);
            if (p->i >= p->n || p->s[p->i] != ':') return jp_fail(p, "expected ':'");
            p->i++;
            v = jp_value(p);
            if (p->T->sig) return NONEV;
            map_set(p->T, m, k, v);
            jp_ws(p);
            if (p->i < p->n && p->s[p->i] == ',') { p->i++; continue; }
            if (p->i < p->n && p->s[p->i] == '}') { p->i++; break; }
            return jp_fail(p, "expected ',' or '}'");
        }
        p->depth--;
        return m;
    }
    if (c == '[') {
        Value l = list_new(4);
        p->i++;
        jp_ws(p);
        if (p->i < p->n && p->s[p->i] == ']') { p->i++; p->depth--; return l; }
        for (;;) {
            Value v = jp_value(p);
            if (p->T->sig) return NONEV;
            list_push(l, v);
            jp_ws(p);
            if (p->i < p->n && p->s[p->i] == ',') { p->i++; continue; }
            if (p->i < p->n && p->s[p->i] == ']') { p->i++; break; }
            return jp_fail(p, "expected ',' or ']'");
        }
        p->depth--;
        return l;
    }
    p->depth--;
    if (c == '"') return jp_string(p);
    if (!strncmp(p->s + p->i, "true", 4)) { p->i += 4; return v_bool(1); }
    if (!strncmp(p->s + p->i, "false", 5)) { p->i += 5; return v_bool(0); }
    if (!strncmp(p->s + p->i, "null", 4)) { p->i += 4; return NONEV; }
    if (!strncmp(p->s + p->i, "NaN", 3)) { p->i += 3; return v_float(NAN); }
    if (!strncmp(p->s + p->i, "Infinity", 8)) { p->i += 8; return v_float(HUGE_VAL); }
    if (!strncmp(p->s + p->i, "-Infinity", 9)) { p->i += 9; return v_float(-HUGE_VAL); }
    if (c == '-' || isdigit((unsigned char)c)) {
        size_t st = p->i;
        int is_f = 0;
        char buf[64];
        if (p->s[p->i] == '-') p->i++;
        while (p->i < p->n && isdigit((unsigned char)p->s[p->i])) p->i++;
        if (p->i < p->n && p->s[p->i] == '.') { is_f = 1; p->i++; while (p->i < p->n && isdigit((unsigned char)p->s[p->i])) p->i++; }
        if (p->i < p->n && (p->s[p->i] == 'e' || p->s[p->i] == 'E')) {
            is_f = 1; p->i++;
            if (p->i < p->n && (p->s[p->i] == '+' || p->s[p->i] == '-')) p->i++;
            while (p->i < p->n && isdigit((unsigned char)p->s[p->i])) p->i++;
        }
        if (p->i - st >= sizeof buf) return v_float(strtod(p->s + st, NULL));
        memcpy(buf, p->s + st, p->i - st);
        buf[p->i - st] = 0;
        if (!is_f) {
            char *e;
            long long v;
            errno = 0;
            v = strtoll(buf, &e, 10);
            if (errno == 0) return v_int((int64_t)v);
        }
        return v_float(strtod(buf, NULL));
    }
    return jp_fail(p, "unexpected character");
}
Value json_parse(Ctx *T, const char *s, size_t len) {
    JP p;
    Value v;
    p.T = T; p.s = s; p.n = len; p.i = 0; p.depth = 0;
    if (len >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) p.i = 3;
    v = jp_value(&p);
    if (T->sig) return NONEV;
    jp_ws(&p);
    if (p.i < p.n) return jp_fail(&p, "extra data after JSON value");
    return v;
}
FN(json_parse_fn) {
    Value s = A0;
    (void)self;
    if (s.t != T_STR) return rt_error_kind(T, "type", "json.parse expects a string, got %s", type_name(s));
    return json_parse(T, AS_STR(s)->data, (size_t)AS_STR(s)->len);
}
FN(json_try_parse) {
    Value s = A0, r;
    (void)self;
    if (s.t != T_STR) return box_new(T_ERR, str_c("json.tryParse expects a string"));
    r = json_parse(T, AS_STR(s)->data, (size_t)AS_STR(s)->len);
    if (T->sig == SIG_ERROR) { Value m = T->errmsg; T->sig = SIG_NONE; return box_new(T_ERR, m); }
    return box_new(T_OK, r);
}
FN(json_stringify) {
    SB sb;
    Value ind = argn(a, 1, "indent");
    int indent = ind.t == T_INT ? (int)ind.u.i : 0;
    (void)self;
    if (truthy(kwarg(a, "compact"))) indent = -1;
    sb_init(&sb);
    json_write(T, A0, &sb, indent, 0, truthy(kwarg(a, "sort_keys")) || truthy(kwarg(a, "sortKeys")));
    if (T->sig) { sb_free(&sb); return NONEV; }
    return str_from_sb(&sb);
}
FN(json_load) {
    Value p = A0;
    size_t n;
    char *s;
    Value r;
    (void)self;
    if (p.t != T_STR) return rt_error_kind(T, "type", "json.load expects a path");
    s = read_text_file(T, AS_STR(p)->data, &n);
    if (!s) return NONEV;
    r = json_parse(T, s, n);
    free(s);
    return r;
}
FN(json_dump) {
    SB sb;
    Value p = A0;
    (void)self;
    if (p.t != T_STR) return rt_error_kind(T, "type", "json.dump expects a path");
    if (policy_path(T, AS_STR(p)->data, 1) < 0) return NONEV;
    sb_init(&sb);
    json_write(T, A1, &sb, (int)arg_int(T, a, 2, "indent", 2), 0, 0);
    if (T->sig) { sb_free(&sb); return NONEV; }
    if (plat_write_file(AS_STR(p)->data, sb.buf, sb.len, 0) < 0) { sb_free(&sb); return rt_error_kind(T, "io", "cannot write '%s'", AS_STR(p)->data); }
    sb_free(&sb);
    return NONEV;
}
static void install_json(Interp *I) {
    Module *m = module_new("json");
    module_fn(m, "parse", json_parse_fn); module_fn(m, "decode", json_parse_fn); module_fn(m, "tryParse", json_try_parse);
    module_fn(m, "stringify", json_stringify); module_fn(m, "encode", json_stringify); module_fn(m, "dumps", json_stringify);
    module_fn(m, "loads", json_parse_fn); module_fn(m, "load", json_load); module_fn(m, "dump", json_dump);
    env_define(I->builtins, m->name, v_obj(T_MODULE, m), 0);
}

/* ═══════════════════════════ csv ══════════════════════════════════════ */
static Value csv_rows(Ctx *T, const char *s, size_t n, char delim) {
    Value rows = list_new(16), row = list_new(8);
    SB cell;
    size_t i = 0;
    int inq = 0, any = 0;
    (void)T;
    if (n >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) i = 3;
    sb_init(&cell);
    for (; i < n; i++) {
        char c = s[i];
        any = 1;
        if (inq) {
            if (c == '"') { if (i + 1 < n && s[i + 1] == '"') { sb_putc(&cell, '"'); i++; } else inq = 0; }
            else sb_putc(&cell, c);
        } else if (c == '"') inq = 1;
        else if (c == delim) { list_push(row, str_new(cell.buf ? cell.buf : "", cell.len)); cell.len = 0; }
        else if (c == '\r' || c == '\n') {
            if (c == '\r' && i + 1 < n && s[i + 1] == '\n') i++;
            list_push(row, str_new(cell.buf ? cell.buf : "", cell.len));
            cell.len = 0;
            list_push(rows, row);
            row = list_new(8);
            any = 0;
        } else sb_putc(&cell, c);
    }
    if (any || cell.len || AS_LIST(row)->len) { list_push(row, str_new(cell.buf ? cell.buf : "", cell.len)); list_push(rows, row); }
    sb_free(&cell);
    return rows;
}
static Value csv_dicts(Ctx *T, Value rows) {
    Value out = list_new(AS_LIST(rows)->len), hdr;
    int64_t r, c;
    if (!AS_LIST(rows)->len) return out;
    hdr = AS_LIST(rows)->items[0];
    for (r = 1; r < AS_LIST(rows)->len; r++) {
        Value row = AS_LIST(rows)->items[r], m = map_new();
        if (AS_LIST(row)->len == 1 && AS_STR(AS_LIST(row)->items[0])->len == 0) continue;
        for (c = 0; c < AS_LIST(hdr)->len; c++)
            map_set(T, m, AS_LIST(hdr)->items[c], c < AS_LIST(row)->len ? AS_LIST(row)->items[c] : v_none());
        list_push(out, m);
    }
    return out;
}
static char csv_delim(Ctx *T, Args *a) { const char *d = arg_str(T, kwarg(a, "delimiter").t == T_STR ? a : a, 99, "delimiter", ","); return d[0] ? d[0] : ','; }
FN(csv_parse) { Value s = A0; (void)self; if (s.t != T_STR) return rt_error_kind(T, "type", "csv.parse expects a string"); return csv_dicts(T, csv_rows(T, AS_STR(s)->data, (size_t)AS_STR(s)->len, csv_delim(T, a))); }
FN(csv_parseRows) { Value s = A0; (void)self; if (s.t != T_STR) return rt_error_kind(T, "type", "csv.parseRows expects a string"); return csv_rows(T, AS_STR(s)->data, (size_t)AS_STR(s)->len, csv_delim(T, a)); }
FN(csv_load) {
    size_t n;
    char *s;
    Value r;
    (void)self;
    if (A0.t != T_STR) return rt_error_kind(T, "type", "csv.load expects a path");
    s = read_text_file(T, AS_STR(A0)->data, &n);
    if (!s) return NONEV;
    r = csv_dicts(T, csv_rows(T, s, n, csv_delim(T, a)));
    free(s);
    return r;
}
FN(csv_loadRows) {
    size_t n;
    char *s;
    Value r;
    (void)self;
    if (A0.t != T_STR) return rt_error_kind(T, "type", "csv.loadRows expects a path");
    s = read_text_file(T, AS_STR(A0)->data, &n);
    if (!s) return NONEV;
    r = csv_rows(T, s, n, csv_delim(T, a));
    free(s);
    return r;
}
static void csv_cell(Ctx *T, SB *sb, Value v) {
    SB c;
    size_t i;
    int q = 0;
    sb_init(&c);
    if (v.t != T_NONE) value_str(T, v, &c);
    for (i = 0; i < c.len; i++) if (c.buf[i] == ',' || c.buf[i] == '"' || c.buf[i] == '\n' || c.buf[i] == '\r') q = 1;
    if (q) {
        sb_putc(sb, '"');
        for (i = 0; i < c.len; i++) { if (c.buf[i] == '"') sb_putc(sb, '"'); sb_putc(sb, c.buf[i]); }
        sb_putc(sb, '"');
    } else if (c.len) sb_put(sb, c.buf, c.len);
    sb_free(&c);
}
static Value csv_stringify_v(Ctx *T, Value rows, Value headers) {
    SB sb;
    int64_t r, c;
    rows = want_list(T, rows, "csv.stringify");
    CHECK(T);
    sb_init(&sb);
    if (!AS_LIST(rows)->len) return str_c("");
    if (AS_LIST(rows)->items[0].t == T_MAP) {
        Value keys = headers.t == T_NONE ? v_none() : want_list(T, headers, "csv headers");
        CHECK(T);
        if (keys.t == T_NONE) {
            Value k;
            int64_t pos = 0;
            keys = list_new(8);
            while (map_iter(AS_LIST(rows)->items[0], &pos, &k, NULL)) list_push(keys, k);
        }
        for (c = 0; c < AS_LIST(keys)->len; c++) { if (c) sb_putc(&sb, ','); csv_cell(T, &sb, AS_LIST(keys)->items[c]); }
        sb_putc(&sb, '\n');
        for (r = 0; r < AS_LIST(rows)->len; r++) {
            Value row = AS_LIST(rows)->items[r];
            for (c = 0; c < AS_LIST(keys)->len; c++) {
                Value v = v_none();
                if (c) sb_putc(&sb, ',');
                if (row.t == T_MAP) map_get(T, row, AS_LIST(keys)->items[c], &v);
                csv_cell(T, &sb, v);
            }
            sb_putc(&sb, '\n');
        }
    } else {
        if (headers.t != T_NONE) {
            Value h = want_list(T, headers, "csv headers");
            CHECK(T);
            for (c = 0; c < AS_LIST(h)->len; c++) { if (c) sb_putc(&sb, ','); csv_cell(T, &sb, AS_LIST(h)->items[c]); }
            sb_putc(&sb, '\n');
        }
        for (r = 0; r < AS_LIST(rows)->len; r++) {
            Value row = iter_to_list(T, AS_LIST(rows)->items[r]);
            CHECK(T);
            for (c = 0; c < AS_LIST(row)->len; c++) { if (c) sb_putc(&sb, ','); csv_cell(T, &sb, AS_LIST(row)->items[c]); }
            sb_putc(&sb, '\n');
        }
    }
    return str_from_sb(&sb);
}
FN(csv_stringify) { (void)self; return csv_stringify_v(T, A0, argn(a, 1, "headers")); }
FN(csv_dump) {
    Value s;
    (void)self;
    if (A0.t != T_STR) return rt_error_kind(T, "type", "csv.dump expects a path");
    s = csv_stringify_v(T, A1, argn(a, 2, "headers"));
    CHECK(T);
    if (policy_path(T, AS_STR(A0)->data, 1) < 0) return NONEV;
    if (plat_write_file(AS_STR(A0)->data, AS_STR(s)->data, (size_t)AS_STR(s)->len, 0) < 0) return rt_error_kind(T, "io", "cannot write '%s'", AS_STR(A0)->data);
    return NONEV;
}
static void install_csv(Interp *I) {
    Module *m = module_new("csv");
    module_fn(m, "parse", csv_parse); module_fn(m, "parseRows", csv_parseRows); module_fn(m, "load", csv_load);
    module_fn(m, "loadRows", csv_loadRows); module_fn(m, "stringify", csv_stringify); module_fn(m, "dump", csv_dump);
    env_define(I->builtins, m->name, v_obj(T_MODULE, m), 0);
}

/* ═══════════════════════════ yaml ═════════════════════════════════════ */
static Value from_yaml(Ctx *T, wy_node *n) {
    size_t i;
    if (!n) return NONEV;
    switch (n->type) {
    case WY_NULL: return NONEV;
    case WY_BOOL: return v_bool(n->b);
    case WY_INT: return v_int(n->i);
    case WY_FLOAT: return v_float(n->f);
    case WY_STR: return str_new(n->s, n->slen);
    case WY_SEQ: { Value l = list_new((int64_t)n->n); for (i = 0; i < n->n; i++) list_push(l, from_yaml(T, n->items[i])); return l; }
    case WY_MAP: {
        Value m = map_new();
        for (i = 0; i < n->n; i++) {
            Value k = from_yaml(T, n->keys[i]);
            if (k.t == T_LIST || k.t == T_MAP) k = to_str(T, k);
            map_set(T, m, k, from_yaml(T, n->items[i]));
        }
        return m;
    }
    }
    return NONEV;
}
static wy_node *to_yaml(Ctx *T, Value v, int depth) {
    wy_node *n;
    if (depth > 100) { rt_error_kind(T, "value", "yaml: value nested too deeply"); return wy_new(WY_NULL); }
    switch (v.t) {
    case T_NONE: return wy_new(WY_NULL);
    case T_BOOL: n = wy_new(WY_BOOL); n->b = (int)v.u.i; return n;
    case T_INT: n = wy_new(WY_INT); n->i = v.u.i; return n;
    case T_FLOAT: n = wy_new(WY_FLOAT); n->f = v.u.f; return n;
    case T_STR: return wy_new_str(AS_STR(v)->data, (size_t)AS_STR(v)->len);
    case T_SOME: case T_OK: case T_ERR: return to_yaml(T, AS_BOX(v)->v, depth);
    case T_MAP: {
        Value k, x;
        int64_t pos = 0;
        n = wy_new(WY_MAP);
        while (map_iter(v, &pos, &k, &x)) wy_map_put(n, to_yaml(T, k, depth + 1), to_yaml(T, x, depth + 1));
        return n;
    }
    case T_INST: {
        Inst *in = AS_INST(v);
        int f;
        n = wy_new(WY_MAP);
        for (f = 0; f < in->n; f++) {
            if (in->fields[f].name->name[0] == '_' && in->fields[f].name->name[1] == '_') continue;
            wy_map_put(n, wy_new_str(in->fields[f].name->name, strlen(in->fields[f].name->name)), to_yaml(T, in->fields[f].v, depth + 1));
        }
        return n;
    }
    default: {
        Value l = iter_to_list(T, v);
        int64_t i;
        if (T->sig) { T->sig = SIG_NONE; { Value s = to_str(T, v); return wy_new_str(AS_STR(s)->data, (size_t)AS_STR(s)->len); } }
        n = wy_new(WY_SEQ);
        for (i = 0; i < AS_LIST(l)->len; i++) wy_seq_push(n, to_yaml(T, AS_LIST(l)->items[i], depth + 1));
        return n;
    }
    }
}
static Value yaml_parse_s(Ctx *T, const char *s, size_t n, int all) {
    char *err = NULL;
    wy_node *root = wy_parse(s, n, all, &err);
    Value r;
    if (!root) { Value e = rt_error_kind(T, "value", "yaml: %s", err ? err : "parse error"); free(err); return e; }
    r = from_yaml(T, root);
    wy_free(root);
    return r;
}
FN(yaml_parse) { (void)self; if (A0.t != T_STR) return rt_error_kind(T, "type", "yaml.parse expects a string"); return yaml_parse_s(T, AS_STR(A0)->data, (size_t)AS_STR(A0)->len, 0); }
FN(yaml_parseAll) { (void)self; if (A0.t != T_STR) return rt_error_kind(T, "type", "yaml.parseAll expects a string"); return yaml_parse_s(T, AS_STR(A0)->data, (size_t)AS_STR(A0)->len, 1); }
FN(yaml_load) {
    size_t n;
    char *s;
    Value r;
    (void)self;
    if (A0.t != T_STR) return rt_error_kind(T, "type", "yaml.load expects a path");
    s = read_text_file(T, AS_STR(A0)->data, &n);
    if (!s) return NONEV;
    r = yaml_parse_s(T, s, n, 0);
    free(s);
    return r;
}
static Value yaml_str(Ctx *T, Value v) {
    wy_node *n = to_yaml(T, v, 0);
    size_t len;
    char *s;
    Value r;
    if (T->sig) { wy_free(n); return NONEV; }
    s = wy_emit(n, &len);
    wy_free(n);
    r = str_new(s, len);
    free(s);
    return r;
}
FN(yaml_stringify) {
    Value s = yaml_str(T, A0);
    int64_t e;
    (void)self; (void)a;
    CHECK(T);
    e = AS_STR(s)->len;
    while (e > 0 && (AS_STR(s)->data[e - 1] == '\n' || AS_STR(s)->data[e - 1] == ' ')) e--;
    return str_new(AS_STR(s)->data, (size_t)e);
}
FN(yaml_dump) {
    Value s;
    (void)self;
    if (A0.t != T_STR) return rt_error_kind(T, "type", "yaml.dump expects a path");
    s = yaml_str(T, A1);
    CHECK(T);
    if (policy_path(T, AS_STR(A0)->data, 1) < 0) return NONEV;
    if (plat_write_file(AS_STR(A0)->data, AS_STR(s)->data, (size_t)AS_STR(s)->len, 0) < 0) return rt_error_kind(T, "io", "cannot write '%s'", AS_STR(A0)->data);
    return NONEV;
}
static void install_yaml(Interp *I) {
    Module *m = module_new("yaml");
    module_fn(m, "parse", yaml_parse); module_fn(m, "parseAll", yaml_parseAll); module_fn(m, "load", yaml_load);
    module_fn(m, "stringify", yaml_stringify); module_fn(m, "dump", yaml_dump);
    env_define(I->builtins, m->name, v_obj(T_MODULE, m), 0);
}

/* ═══════════════════════════ regex ════════════════════════════════════ */
typedef struct ReH { wre *re; } ReH;
static void re_fin(void *p) { ReH *h = (ReH *)p; wre_free(h->re); free(h); }
static Value re_getattr(Ctx *T, Value self, Sym *name, int *found);
static const NativeType REGEX_T = { "Regex", re_getattr, re_fin, NULL };

#define RE_CACHE 64
static struct { char *pat; int flags; wre *re; } re_cache[RE_CACHE];
static int re_cache_next;
static wre *compile_cached(Ctx *T, const char *pat, size_t plen, int flags) {
    int i;
    char *err = NULL;
    wre *re;
    for (i = 0; i < RE_CACHE; i++)
        if (re_cache[i].pat && re_cache[i].flags == flags && strlen(re_cache[i].pat) == plen && !memcmp(re_cache[i].pat, pat, plen)) return re_cache[i].re;
    re = wre_compile(pat, plen, flags, &err);
    if (!re) { rt_error_kind(T, "value", "invalid regex /%.*s/: %s", (int)plen, pat, err ? err : "?"); free(err); return NULL; }
    i = re_cache_next++ % RE_CACHE;
    if (re_cache[i].pat) { free(re_cache[i].pat); wre_free(re_cache[i].re); }
    re_cache[i].pat = wk_strndup(pat, plen);
    re_cache[i].flags = flags;
    re_cache[i].re = re;
    return re;
}
static int re_flags(Ctx *T, Args *a) {
    const char *f = arg_str(T, a, 99, "flags", "");
    int r = 0;
    for (; *f; f++) {
        if (*f == 'i') r |= WRE_ICASE;
        else if (*f == 'm') r |= WRE_MULTILINE;
        else if (*f == 's') r |= WRE_DOTALL;
        else if (*f == 'x') r |= WRE_VERBOSE;
    }
    return r;
}
/* resolve (re, subject) from either a Regex object (self) or (pattern, subject) args */
static wre *re_from(Ctx *T, Value self, Args *a, int *argi) {
    if (self.t == T_NATIVE && AS_NATIVE(self)->type == &REGEX_T) { *argi = 0; return ((ReH *)AS_NATIVE(self)->ptr)->re; }
    *argi = 1;
    if (A0.t != T_STR) { rt_error_kind(T, "type", "regex functions take a pattern string first, got %s", type_name(A0)); return NULL; }
    return compile_cached(T, AS_STR(A0)->data, (size_t)AS_STR(A0)->len, re_flags(T, a));
}
static int re_exec(Ctx *T, wre *re, Str *s, size_t start, int mode, ptrdiff_t *caps) {
    int r = wre_exec(re, s->data, (size_t)s->len, start, mode, caps);
    if (r < 0) rt_error_kind(T, "limit", "regex backtracking limit exceeded (simplify the pattern)");
    return r;
}
static Value group_val(Str *s, ptrdiff_t *caps, int g) {
    if (caps[2 * g] < 0) return NONEV;
    return str_new(s->data + caps[2 * g], (size_t)(caps[2 * g + 1] - caps[2 * g]));
}
static Value subj(Ctx *T, Args *a, int i) {
    Value v = argn(a, i, NULL);
    if (v.t != T_STR) { rt_error_kind(T, "type", "regex subject must be a string, got %s", type_name(v)); return NONEV; }
    return v;
}
static Value re_match_mode(Ctx *T, Value self, Args *a, int mode) {
    int ai, r;
    wre *re = re_from(T, self, a, &ai);
    Value s;
    ptrdiff_t *caps;
    if (!re) return NONEV;
    s = subj(T, a, ai);
    CHECK(T);
    caps = (ptrdiff_t *)gc_alloc(sizeof(ptrdiff_t) * (size_t)(2 * (wre_ngroups(re) + 1)), GC_ATOMIC);
    r = re_exec(T, re, AS_STR(s), 0, mode, caps);
    if (r <= 0) return NONEV;
    return box_new(T_SOME, group_val(AS_STR(s), caps, 0));
}
FN(re_match) { return re_match_mode(T, self, a, 1); }
FN(re_search) { return re_match_mode(T, self, a, 0); }
FN(re_fullmatch) { return re_match_mode(T, self, a, 2); }
FN(re_test) {
    int ai, r;
    wre *re = re_from(T, self, a, &ai);
    Value s;
    ptrdiff_t caps[2 * 64];
    ptrdiff_t *cp = caps;
    if (!re) return NONEV;
    s = subj(T, a, ai);
    CHECK(T);
    if (wre_ngroups(re) >= 63) cp = (ptrdiff_t *)gc_alloc(sizeof(ptrdiff_t) * (size_t)(2 * (wre_ngroups(re) + 1)), GC_ATOMIC);
    r = re_exec(T, re, AS_STR(s), 0, 0, cp);
    return v_bool(r > 0);
}
FN(re_groups) {
    int ai, r, g, ng;
    wre *re = re_from(T, self, a, &ai);
    Value s, out;
    ptrdiff_t *caps;
    if (!re) return NONEV;
    s = subj(T, a, ai);
    CHECK(T);
    ng = wre_ngroups(re);
    caps = (ptrdiff_t *)gc_alloc(sizeof(ptrdiff_t) * (size_t)(2 * (ng + 1)), GC_ATOMIC);
    r = re_exec(T, re, AS_STR(s), 0, 0, caps);
    if (r <= 0) return NONEV;
    out = list_new(ng + 1);
    for (g = 0; g <= ng; g++) list_push(out, group_val(AS_STR(s), caps, g));
    return out;
}
FN(re_findAll) {
    int ai, g, ng;
    wre *re = re_from(T, self, a, &ai);
    Value s, out;
    ptrdiff_t *caps;
    size_t pos = 0;
    if (!re) return NONEV;
    s = subj(T, a, ai);
    CHECK(T);
    ng = wre_ngroups(re);
    caps = (ptrdiff_t *)gc_alloc(sizeof(ptrdiff_t) * (size_t)(2 * (ng + 1)), GC_ATOMIC);
    out = list_new(8);
    while (pos <= (size_t)AS_STR(s)->len) {
        int r = re_exec(T, re, AS_STR(s), pos, 0, caps);
        if (r < 0) return NONEV;
        if (r == 0) break;
        if (ng == 0) list_push(out, group_val(AS_STR(s), caps, 0));
        else if (ng == 1) { Value v = group_val(AS_STR(s), caps, 1); list_push(out, v.t == T_NONE ? str_c("") : v); }
        else {
            Value t = tuple_new(ng);
            for (g = 1; g <= ng; g++) { Value v = group_val(AS_STR(s), caps, g); AS_TUPLE(t)->items[g - 1] = v.t == T_NONE ? str_c("") : v; }
            list_push(out, t);
        }
        if (caps[1] == caps[0]) {
            pos = (size_t)caps[1] + 1;
            while (pos < (size_t)AS_STR(s)->len && ((unsigned char)AS_STR(s)->data[pos] & 0xC0) == 0x80) pos++;
        } else pos = (size_t)caps[1];
    }
    return out;
}
FN(re_matches) {
    /* list of {match, start, end, groups} */
    int ai, g, ng;
    wre *re = re_from(T, self, a, &ai);
    Value s, out;
    ptrdiff_t *caps;
    size_t pos = 0;
    if (!re) return NONEV;
    s = subj(T, a, ai);
    CHECK(T);
    ng = wre_ngroups(re);
    caps = (ptrdiff_t *)gc_alloc(sizeof(ptrdiff_t) * (size_t)(2 * (ng + 1)), GC_ATOMIC);
    out = list_new(8);
    while (pos <= (size_t)AS_STR(s)->len) {
        int r = re_exec(T, re, AS_STR(s), pos, 0, caps);
        Value m, gl;
        if (r <= 0) break;
        m = map_new();
        map_set_c(m, "match", group_val(AS_STR(s), caps, 0));
        map_set_c(m, "start", v_int(caps[0]));
        map_set_c(m, "end", v_int(caps[1]));
        gl = list_new(ng);
        for (g = 1; g <= ng; g++) list_push(gl, group_val(AS_STR(s), caps, g));
        map_set_c(m, "groups", gl);
        list_push(out, m);
        pos = caps[1] == caps[0] ? (size_t)caps[1] + 1 : (size_t)caps[1];
    }
    return out;
}
static void expand_repl(Ctx *T, SB *sb, const char *r, size_t rl, Str *s, ptrdiff_t *caps, int ng, wre *re) {
    size_t i;
    for (i = 0; i < rl; i++) {
        if (r[i] == '\\' && i + 1 < rl) {
            char c = r[i + 1];
            if (isdigit((unsigned char)c)) {
                int g = c - '0';
                i++;
                if (i + 1 < rl && isdigit((unsigned char)r[i + 1]) && g * 10 + (r[i + 1] - '0') <= ng) { g = g * 10 + (r[i + 1] - '0'); i++; }
                if (g <= ng && caps[2 * g] >= 0) sb_put(sb, s->data + caps[2 * g], (size_t)(caps[2 * g + 1] - caps[2 * g]));
                continue;
            }
            if (c == 'g' && i + 2 < rl && r[i + 2] == '<') {
                const char *e = memchr(r + i + 3, '>', rl - i - 3);
                if (e) {
                    char name[64];
                    size_t nl = (size_t)(e - (r + i + 3));
                    int g;
                    if (nl >= sizeof name) nl = sizeof name - 1;
                    memcpy(name, r + i + 3, nl);
                    name[nl] = 0;
                    g = isdigit((unsigned char)name[0]) ? atoi(name) : wre_group_index(re, name);
                    if (g >= 0 && g <= ng && caps[2 * g] >= 0) sb_put(sb, s->data + caps[2 * g], (size_t)(caps[2 * g + 1] - caps[2 * g]));
                    i = (size_t)(e - r);
                    continue;
                }
            }
            if (c == 'n') { sb_putc(sb, '\n'); i++; continue; }
            if (c == '\\') { sb_putc(sb, '\\'); i++; continue; }
        }
        if (r[i] == '$' && i + 1 < rl && isdigit((unsigned char)r[i + 1])) {
            int g = r[i + 1] - '0';
            i++;
            if (g <= ng && caps[2 * g] >= 0) sb_put(sb, s->data + caps[2 * g], (size_t)(caps[2 * g + 1] - caps[2 * g]));
            continue;
        }
        sb_putc(sb, r[i]);
    }
    (void)T;
}
FN(re_replace) {
    /* regex.replace(pattern, repl, subject) — repl may be a string or fn(match) */
    int ai, ng;
    wre *re = re_from(T, self, a, &ai);
    Value repl, s;
    ptrdiff_t *caps;
    size_t pos = 0, last = 0;
    int64_t count = arg_int(T, a, ai + 2, "count", 0), done = 0;
    SB sb;
    if (!re) return NONEV;
    repl = argn(a, ai, NULL);
    s = subj(T, a, ai + 1);
    CHECK(T);
    ng = wre_ngroups(re);
    caps = (ptrdiff_t *)gc_alloc(sizeof(ptrdiff_t) * (size_t)(2 * (ng + 1)), GC_ATOMIC);
    sb_init(&sb);
    while (pos <= (size_t)AS_STR(s)->len && (count <= 0 || done < count)) {
        int r = re_exec(T, re, AS_STR(s), pos, 0, caps);
        if (r < 0) { sb_free(&sb); return NONEV; }
        if (r == 0) break;
        sb_put(&sb, AS_STR(s)->data + last, (size_t)(caps[0] - (ptrdiff_t)last));
        if (repl.t == T_STR) expand_repl(T, &sb, AS_STR(repl)->data, (size_t)AS_STR(repl)->len, AS_STR(s), caps, ng, re);
        else {
            Value rv = call1(T, repl, group_val(AS_STR(s), caps, 0));
            if (T->sig) { sb_free(&sb); return NONEV; }
            value_str(T, rv, &sb);
        }
        last = (size_t)caps[1];
        done++;
        if (caps[1] == caps[0]) {
            if ((size_t)caps[1] < (size_t)AS_STR(s)->len) sb_putc(&sb, AS_STR(s)->data[caps[1]]);
            pos = (size_t)caps[1] + 1;
            last = pos;
        } else pos = (size_t)caps[1];
    }
    if (last < (size_t)AS_STR(s)->len) sb_put(&sb, AS_STR(s)->data + last, (size_t)AS_STR(s)->len - last);
    return str_from_sb(&sb);
}
FN(re_split) {
    int ai, ng, g;
    wre *re = re_from(T, self, a, &ai);
    Value s, out;
    ptrdiff_t *caps;
    size_t pos = 0, last = 0;
    if (!re) return NONEV;
    s = subj(T, a, ai);
    CHECK(T);
    ng = wre_ngroups(re);
    caps = (ptrdiff_t *)gc_alloc(sizeof(ptrdiff_t) * (size_t)(2 * (ng + 1)), GC_ATOMIC);
    out = list_new(8);
    while (pos <= (size_t)AS_STR(s)->len) {
        int r = re_exec(T, re, AS_STR(s), pos, 0, caps);
        if (r <= 0) break;
        if (caps[1] == caps[0]) {
            if ((size_t)caps[0] >= (size_t)AS_STR(s)->len) break;
            if (caps[0] == 0 || (size_t)caps[0] == last) { pos = (size_t)caps[0] + 1; continue; }
        }
        list_push(out, str_new(AS_STR(s)->data + last, (size_t)(caps[0] - (ptrdiff_t)last)));
        for (g = 1; g <= ng; g++) list_push(out, group_val(AS_STR(s), caps, g));
        last = (size_t)caps[1];
        pos = caps[1] == caps[0] ? (size_t)caps[1] + 1 : (size_t)caps[1];
    }
    list_push(out, str_new(AS_STR(s)->data + last, (size_t)AS_STR(s)->len - last));
    return out;
}
FN(re_escape) {
    const char *s = arg_str(T, a, 0, NULL, "");
    SB sb;
    (void)self;
    sb_init(&sb);
    for (; *s; s++) { if (strchr("\\.^$|?*+()[]{}-/ #&~", *s)) sb_putc(&sb, '\\'); sb_putc(&sb, *s); }
    return str_from_sb(&sb);
}
FN(re_compile) {
    ReH *h;
    char *err = NULL;
    (void)self;
    if (A0.t != T_STR) return rt_error_kind(T, "type", "regex.compile expects a pattern string");
    h = (ReH *)calloc(1, sizeof *h);
    h->re = wre_compile(AS_STR(A0)->data, (size_t)AS_STR(A0)->len, re_flags(T, a), &err);
    if (!h->re) { Value e = rt_error_kind(T, "value", "invalid regex /%s/: %s", AS_STR(A0)->data, err ? err : "?"); free(err); free(h); return e; }
    return native_new(&REGEX_T, h);
}
static Value re_getattr(Ctx *T, Value self, Sym *name, int *found) {
    static const struct { const char *n; BuiltinFn f; } tab[] = {
        {"match", re_match}, {"search", re_search}, {"fullmatch", re_fullmatch}, {"fullMatch", re_fullmatch},
        {"test", re_test}, {"groups", re_groups}, {"findAll", re_findAll}, {"findall", re_findAll},
        {"matches", re_matches}, {"replace", re_replace}, {"sub", re_replace}, {"split", re_split}, {NULL, NULL}
    };
    int i;
    (void)T;
    for (i = 0; tab[i].n; i++) if (!strcmp(tab[i].n, name->name)) { *found = 1; return mk_builtin_sym(name, tab[i].f, self); }
    *found = 0;
    return NONEV;
}
Value regex_call(Ctx *T, Value obj, Args *a, int *handled) {
    *handled = 0;
    if (obj.t == T_NATIVE && AS_NATIVE(obj)->type == &REGEX_T) {
        *handled = 1;
        return re_search(T, obj, a);
    }
    return NONEV;
}
static void install_regex(Interp *I) {
    Module *m = module_new("regex");
    module_fn(m, "match", re_match); module_fn(m, "search", re_search); module_fn(m, "fullmatch", re_fullmatch);
    module_fn(m, "fullMatch", re_fullmatch); module_fn(m, "test", re_test); module_fn(m, "groups", re_groups);
    module_fn(m, "findAll", re_findAll); module_fn(m, "findall", re_findAll); module_fn(m, "matches", re_matches);
    module_fn(m, "replace", re_replace); module_fn(m, "sub", re_replace); module_fn(m, "split", re_split);
    module_fn(m, "escape", re_escape); module_fn(m, "compile", re_compile);
    env_define(I->builtins, m->name, v_obj(T_MODULE, m), 0);
    env_define(I->builtins, sym_c("re"), v_obj(T_MODULE, m), 0);
}

/* ═══════════════════════════ crypto ═══════════════════════════════════ */
static Value bytes_of(Ctx *T, Value v, SB *sb) {
    sb_init(sb);
    if (v.t == T_STR) { sb_put(sb, AS_STR(v)->data, (size_t)AS_STR(v)->len); return v; }
    if (v.t == T_LIST) {
        int64_t i;
        for (i = 0; i < AS_LIST(v)->len; i++) sb_putc(sb, (char)num_i(AS_LIST(v)->items[i]));
        return v;
    }
    v = to_str(T, v);
    sb_put(sb, AS_STR(v)->data, (size_t)AS_STR(v)->len);
    return v;
}
#define HASHFN(name, fn, n) FN(cr_##name) { SB b; uint8_t out[n]; char hex[2 * n + 1]; (void)self; bytes_of(T, A0, &b); fn(b.buf ? b.buf : "", b.len, out); sb_free(&b); whash_hex(out, n, hex); return str_new(hex, 2 * n); }
HASHFN(md5, whash_md5, 16)
HASHFN(sha1, whash_sha1, 20)
HASHFN(sha256, whash_sha256, 32)
HASHFN(sha512, whash_sha512, 64)
FN(cr_hmac) {
    SB k, m;
    uint8_t out[32];
    char hex[65];
    (void)self;
    bytes_of(T, A0, &k);
    bytes_of(T, A1, &m);
    whash_hmac_sha256(k.buf ? k.buf : "", k.len, m.buf ? m.buf : "", m.len, out);
    sb_free(&k); sb_free(&m);
    whash_hex(out, 32, hex);
    return str_new(hex, 64);
}
FN(cr_random_bytes) {
    int64_t n = arg_int(T, a, 0, NULL, 16), i;
    unsigned char *b;
    Value out;
    (void)self;
    CHECK(T);
    if (n < 0 || n > 1 << 24) return rt_error_kind(T, "value", "crypto.randomBytes: bad length");
    b = (unsigned char *)malloc((size_t)n + 1);
    plat_random_bytes(b, (size_t)n);
    out = list_new(n);
    for (i = 0; i < n; i++) list_push(out, v_int(b[i]));
    free(b);
    return out;
}
FN(cr_random_hex) {
    int64_t n = arg_int(T, a, 0, NULL, 16);
    unsigned char *b;
    char *hex;
    Value r;
    (void)self;
    CHECK(T);
    if (n < 0 || n > 1 << 20) return rt_error_kind(T, "value", "crypto.randomHex: bad length");
    b = (unsigned char *)malloc((size_t)n + 1);
    hex = (char *)malloc((size_t)n * 2 + 1);
    plat_random_bytes(b, (size_t)n);
    whash_hex(b, (size_t)n, hex);
    r = str_new(hex, (size_t)n * 2);
    free(b); free(hex);
    return r;
}
FN(cr_uuid) { UNUSED; return uuid4(); }
FN(cr_b64enc) {
    SB b;
    char *out;
    size_t n;
    Value r;
    (void)self;
    bytes_of(T, A0, &b);
    out = (char *)malloc(4 * ((b.len + 2) / 3) + 1);
    n = whash_b64_encode(b.buf ? b.buf : "", b.len, out);
    if (truthy(kwarg(a, "url"))) { size_t i; for (i = 0; i < n; i++) { if (out[i] == '+') out[i] = '-'; else if (out[i] == '/') out[i] = '_'; } while (n && out[n - 1] == '=') n--; }
    r = str_new(out, n);
    free(out);
    sb_free(&b);
    return r;
}
FN(cr_b64dec) {
    Value s = A0, r;
    uint8_t *out;
    size_t n;
    (void)self;
    if (s.t != T_STR) return rt_error_kind(T, "type", "base64 decode expects a string");
    out = (uint8_t *)malloc((size_t)AS_STR(s)->len * 3 / 4 + 4);
    n = whash_b64_decode(AS_STR(s)->data, (size_t)AS_STR(s)->len, out);
    if (n == (size_t)-1) { free(out); return rt_error_kind(T, "value", "invalid base64 input"); }
    r = str_new((char *)out, n);
    free(out);
    return r;
}
FN(cr_hex) {
    SB b;
    char *hex;
    Value r;
    (void)self;
    bytes_of(T, A0, &b);
    hex = (char *)malloc(b.len * 2 + 1);
    whash_hex((const uint8_t *)(b.buf ? b.buf : ""), b.len, hex);
    r = str_new(hex, b.len * 2);
    free(hex);
    sb_free(&b);
    return r;
}
static void install_crypto(Interp *I) {
    Module *m = module_new("crypto");
    module_fn(m, "md5", cr_md5); module_fn(m, "sha1", cr_sha1); module_fn(m, "sha256", cr_sha256);
    module_fn(m, "sha512", cr_sha512); module_fn(m, "hmac", cr_hmac); module_fn(m, "hmacSha256", cr_hmac);
    module_fn(m, "random_bytes", cr_random_bytes); module_fn(m, "randomBytes", cr_random_bytes);
    module_fn(m, "randomHex", cr_random_hex); module_fn(m, "uuid", cr_uuid);
    module_fn(m, "base64Encode", cr_b64enc); module_fn(m, "base64Decode", cr_b64dec); module_fn(m, "hex", cr_hex);
    env_define(I->builtins, m->name, v_obj(T_MODULE, m), 0);
    {
        Module *b = module_new("base64");
        module_fn(b, "encode", cr_b64enc); module_fn(b, "decode", cr_b64dec);
        env_define(I->builtins, b->name, v_obj(T_MODULE, b), 0);
    }
}

void mod_core_install(Interp *I) {
    install_math(I);
    install_stats(I);
    install_rand(I);
    install_time(I);
    install_os(I);
    install_file(I);
    install_json(I);
    install_csv(I);
    install_yaml(I);
    install_regex(I);
    install_crypto(I);
}
