/*
 * libwaka — embedding API (see libwaka.h).
 *
 * Copyright (c) 2025-2026 Vern AllWorks LLC (vernallworks.com). MIT License.
 *
 * All interpreter work happens on one internal thread with a large stack that
 * is registered with the garbage collector. API calls hand a request to that
 * thread and wait for it, so host threads never touch interpreter state.
 */
#define LIBWAKA_BUILD 1
#include "waka.h"
#include "libwaka.h"
#include <signal.h>
#include <ctype.h>


typedef struct HostFn { waka_host_fn fn; void *user; char *name; } HostFn;

struct waka_vm {
    Interp *I;
    Ctx *T;
    Policy pol;
    waka_output_fn out_fn;
    void *out_user;
    HostFn **fns;
    int nfns;
    int has_seed;
    unsigned long long seed;
    void *roots[2];   /* keeps I and T reachable for the collector */
};

/* ── the interpreter thread ── */
enum { R_NEW, R_FREE, R_RESET, R_EVAL, R_REGISTER, R_CHECK, R_FORMAT };
typedef struct Req {
    int kind;
    waka_vm *vm;
    const char *code, *name;
    double timeout;
    HostFn *fn;
    char *result;
    int rc;
} Req;

static plat_mutex q_m, call_m;
static plat_cond q_c, d_c;
static Req *pending;
static int req_done;
static int started;
static WThread *worker_th;
static plat_mutex init_m;
static volatile int init_ok;

static void do_request(Req *r);

static void worker2(void *base) {
    WThread *th = thread_register(base);
    worker_th = th;
    plat_mutex_lock(&q_m);
    started = 1;
    plat_cond_broadcast(&d_c);
    for (;;) {
        Req *r;
        while (!pending) plat_cond_wait(&q_c, &q_m);
        r = pending;
        plat_mutex_unlock(&q_m);
        gil_acquire(th);
        do_request(r);
        gil_release(th);
        plat_mutex_lock(&q_m);
        pending = NULL;
        req_done = 1;
        plat_cond_broadcast(&d_c);
    }
}
static void worker(void *arg) {
    volatile char base = 0;
    (void)arg;
    worker2((void *)&base);
}

static int ensure_started(void) {
    static int once;
    if (init_ok) return 1;
    if (!once) {
        /* not thread-safe on the very first call; documented as "create the first vm from one thread" */
        once = 1;
        plat_mutex_init(&init_m);
    }
    plat_mutex_lock(&init_m);
    if (!init_ok) {
#ifndef _WIN32
        {
            /* a closed network peer must not kill the host application */
            void (*old)(int) = signal(SIGPIPE, SIG_IGN);
            if (old != SIG_DFL && old != SIG_ERR) signal(SIGPIPE, old);   /* keep the host's own handler */
        }
#endif
        gc_init();
        plat_mutex_init(&q_m);
        plat_mutex_init(&call_m);
        plat_cond_init(&q_c);
        plat_cond_init(&d_c);
        if (plat_thread_start(worker, NULL, (size_t)256 << 20) != 0 &&
            plat_thread_start(worker, NULL, (size_t)64 << 20) != 0 &&
            plat_thread_start(worker, NULL, (size_t)16 << 20) != 0) {
            plat_mutex_unlock(&init_m);
            return 0;
        }
        plat_mutex_lock(&q_m);
        while (!started) plat_cond_wait(&d_c, &q_m);
        plat_mutex_unlock(&q_m);
        init_ok = 1;
    }
    plat_mutex_unlock(&init_m);
    return 1;
}

static char *err_json(const char *kind, const char *msg) {
    SB j;
    sb_init(&j);
    sb_puts(&j, "{\"ok\":false,\"value\":null,\"value_json\":null,\"stdout\":\"\",\"stderr\":\"\",\"error\":{\"kind\":");
    json_escape(&j, kind, (size_t)-1);
    sb_puts(&j, ",\"message\":");
    json_escape(&j, msg, (size_t)-1);
    sb_puts(&j, ",\"file\":\"\",\"line\":0,\"col\":0,\"stack\":[]},\"duration_ms\":0,\"truncated\":false}");
    return sb_take(&j);
}

static int submit(Req *r) {
    if (!ensure_started()) return -1;
    if (worker_th && thread_current() == worker_th) return -2;   /* called from a host function or output handler */
    plat_mutex_lock(&call_m);
    plat_mutex_lock(&q_m);
    pending = r;
    req_done = 0;
    plat_cond_signal(&q_c);
    while (!req_done) plat_cond_wait(&d_c, &q_m);
    plat_mutex_unlock(&q_m);
    plat_mutex_unlock(&call_m);
    return 0;
}

/* ── host functions ── */
static const NativeType HOSTFN_T = { "host_function", NULL, NULL, NULL };

static Value host_call(Ctx *T, Value self, Args *a) {
    HostFn *h = (HostFn *)AS_NATIVE(self)->ptr;
    SB j;
    char *res;
    int i, is_error = 0;
    Value out;
    sb_init(&j);
    sb_putc(&j, '[');
    for (i = 0; i < a->argc; i++) {
        if (i) sb_putc(&j, ',');
        json_write(T, a->argv[i], &j, -1, 0, 0);
        if (T->sig) { sb_free(&j); return NONEV; }
    }
    if (a->nkw) {
        if (a->argc) sb_putc(&j, ',');
        sb_putc(&j, '{');
        for (i = 0; i < a->nkw; i++) {
            if (i) sb_putc(&j, ',');
            json_escape(&j, AS_STR(a->kwn[i]->str)->data, (size_t)AS_STR(a->kwn[i]->str)->len);
            sb_putc(&j, ':');
            json_write(T, a->kwv[i], &j, -1, 0, 0);
            if (T->sig) { sb_free(&j); return NONEV; }
        }
        sb_putc(&j, '}');
    }
    sb_putc(&j, ']');
    BLOCKING_BEGIN(T);
    res = h->fn(h->user, j.buf, &is_error);
    BLOCKING_END(T);
    sb_free(&j);
    if (is_error) {
        Value e = rt_error_kind(T, "host", "%s: %s", h->name, res ? res : "host function failed");
        free(res);
        return e;
    }
    if (!res) return v_none();
    out = json_parse(T, res, strlen(res));
    if (T->sig) {
        T->sig = SIG_NONE;
        out = rt_error_kind(T, "host", "%s returned invalid JSON", h->name);
    }
    free(res);
    return out;
}

static void install_fn(waka_vm *vm, HostFn *h) {
    Value self = native_new(&HOSTFN_T, h);
    env_define(vm->I->globals, sym_c(h->name), mk_builtin_sym(sym_c(h->name), host_call, self), 0);
}

/* ── sessions ── */
static void session_new(waka_vm *vm) {
    int i;
    vm->I = interp_new("<embed>", NULL, &vm->pol);
    vm->T = ctx_new(vm->I, worker_th);
    vm->roots[0] = vm->I;
    vm->roots[1] = vm->T;
    if (vm->has_seed) rng_seed(vm->I, vm->seed);
    for (i = 0; i < vm->nfns; i++) install_fn(vm, vm->fns[i]);
}

static char *session_eval(waka_vm *vm, const char *code, const char *name, double timeout) {
    Interp *I = vm->I;
    Ctx *T = vm->T;
    SB out, err, resp;
    Diag d;
    Program *p;
    Value last = v_none();
    int has_value = 0;
    double t0 = plat_monotonic(), tmo = timeout > 0 ? timeout : vm->pol.timeout;
    vm->pol.interrupt = 0;
    vm->pol.steps = 0;
    vm->pol.deadline = tmo > 0 ? t0 + tmo : 0;
    sb_init(&out); sb_init(&err); sb_init(&resp);
    I->out.f = NULL; I->out.buf = &out; I->out.written = 0; I->out.truncated = 0; I->out.limit = vm->pol.max_output;
    I->err.f = NULL; I->err.buf = &err; I->err.written = 0; I->err.truncated = 0; I->err.limit = vm->pol.max_output;
    I->out.cb = vm->out_fn; I->out.cb_ud = vm->out_user;
    I->err.cb = vm->out_fn; I->err.cb_ud = vm->out_user;
    T->sig = SIG_NONE;
    p = parse_program(code, strlen(code), name, 0, &d);
    if (!p) {
        sb_puts(&resp, "{\"ok\":false,\"value\":null,\"value_json\":null,\"stdout\":\"\",\"stderr\":\"\",\"error\":{\"kind\":\"syntax\",\"message\":");
        json_escape(&resp, d.message ? d.message : "syntax error", (size_t)-1);
        sb_puts(&resp, ",\"file\":");
        json_escape(&resp, name, (size_t)-1);
        sb_printf(&resp, ",\"line\":%d,\"col\":%d,\"stack\":[]},\"duration_ms\":%.1f,\"truncated\":false}", d.line, d.col, (plat_monotonic() - t0) * 1000.0);
    } else {
        int sig;
        interp_expand_macros(I, p);
        last = interp_eval_repl(T, p, &has_value);
        sig = T->sig;
        sb_printf(&resp, "{\"ok\":%s,\"value\":", sig == SIG_NONE ? "true" : "false");
        if (!sig && has_value) { SB r; sb_init(&r); value_repr(T, last, &r); json_escape(&resp, r.buf ? r.buf : "", r.len); sb_free(&r); }
        else sb_puts(&resp, "null");
        sb_puts(&resp, ",\"value_json\":");
        if (!sig && has_value) {
            SB v;
            sb_init(&v);
            json_write(T, last, &v, -1, 0, 0);
            if (T->sig) { T->sig = SIG_NONE; sb_puts(&resp, "null"); }
            else sb_put(&resp, v.buf ? v.buf : "null", v.buf ? v.len : 4);
            sb_free(&v);
        } else sb_puts(&resp, "null");
        sb_puts(&resp, ",\"stdout\":");
        json_escape(&resp, out.buf ? out.buf : "", out.len);
        sb_puts(&resp, ",\"stderr\":");
        json_escape(&resp, err.buf ? err.buf : "", err.len);
        sb_puts(&resp, ",\"error\":");
        if (sig == SIG_ERROR || sig == SIG_PANIC) { char *e = interp_error_json(T); sb_puts(&resp, e); free(e); }
        else if (sig == SIG_EXIT) sb_printf(&resp, "{\"kind\":\"exit\",\"message\":\"exit(%lld)\",\"file\":\"\",\"line\":0,\"col\":0,\"stack\":[]}", (long long)T->sigval.u.i);
        else sb_puts(&resp, "null");
        sb_printf(&resp, ",\"duration_ms\":%.1f,\"truncated\":%s}", (plat_monotonic() - t0) * 1000.0,
                  (I->out.truncated || I->err.truncated) ? "true" : "false");
    }
    I->out.cb = I->err.cb = NULL;
    I->out.buf = I->err.buf = NULL;
    sb_free(&out); sb_free(&err);
    T->sig = SIG_NONE;
    vm->pol.deadline = 0;
    return sb_take(&resp);
}

static char *check_json(const char *code) {
    Diag pd, *ds = NULL;
    int nd = 0, k, errs = 0;
    SB j;
    Program *p = parse_program(code, strlen(code), "<code>", 0, &pd);
    if (!p) { ds = &pd; nd = 1; errs = 1; }
    else errs = check_program(p, &ds, &nd);
    sb_init(&j);
    sb_printf(&j, "{\"ok\":%s,\"errors\":%d,\"warnings\":%d,\"diagnostics\":[", errs ? "false" : "true", errs, nd - errs);
    for (k = 0; k < nd; k++) { if (k) sb_putc(&j, ','); diag_json(&j, &ds[k]); }
    sb_puts(&j, "]}");
    return sb_take(&j);
}

static char *format_json(const char *code) {
    SB out, j;
    Diag d;
    sb_init(&out);
    sb_init(&j);
    if (fmt_source(code, strlen(code), "<code>", &out, &d) < 0) {
        sb_puts(&j, "{\"ok\":false,\"error\":{\"kind\":\"syntax\",\"message\":");
        json_escape(&j, d.message ? d.message : "syntax error", (size_t)-1);
        sb_printf(&j, ",\"line\":%d,\"col\":%d}}", d.line, d.col);
    } else {
        sb_puts(&j, "{\"ok\":true,\"code\":");
        json_escape(&j, out.buf ? out.buf : "", out.len);
        sb_puts(&j, "}");
    }
    sb_free(&out);
    return sb_take(&j);
}

static void do_request(Req *r) {
    waka_vm *vm = r->vm;
    switch (r->kind) {
    case R_NEW:
        session_new(vm);
        gc_add_root(vm->roots, sizeof vm->roots);
        r->rc = 0;
        break;
    case R_RESET:
        session_new(vm);
        r->rc = 0;
        break;
    case R_FREE:
        gc_remove_root(vm->roots);
        vm->I = NULL; vm->T = NULL;
        r->rc = 0;
        break;
    case R_EVAL:
        r->result = session_eval(vm, r->code, r->name ? r->name : "<embed>", r->timeout);
        break;
    case R_REGISTER:
        install_fn(vm, r->fn);
        r->rc = 0;
        break;
    case R_CHECK:
        r->result = check_json(r->code);
        break;
    case R_FORMAT:
        r->result = format_json(r->code);
        break;
    }
}

/* ── public API ── */
static void add_dir(char ***v, int *n, const char *d) {
    *v = (char **)realloc(*v, sizeof(char *) * (size_t)(*n + 1));
    (*v)[(*n)++] = wk_strdup(d);
}

void waka_config_init(waka_config *cfg) {
    memset(cfg, 0, sizeof *cfg);
    cfg->sandbox = 1;
}

waka_vm *waka_new(const waka_config *cfg) {
    waka_config def;
    waka_vm *vm;
    Req r;
    int i;
    if (!cfg) { waka_config_init(&def); cfg = &def; }
    if (!ensure_started()) return NULL;
    if (cfg->temp_dir && *cfg->temp_dir) {
        char *old = plat_temp_override;
        plat_temp_override = wk_strdup(cfg->temp_dir);
        free(old);
    }
    vm = (waka_vm *)calloc(1, sizeof *vm);
    if (!vm) return NULL;
    vm->pol.sandbox = cfg->sandbox;
    vm->pol.embedded = 1;
    vm->pol.allow_net = cfg->allow_net;
    vm->pol.allow_shell = cfg->allow_shell;
    vm->pol.allow_ffi = cfg->allow_ffi;
    vm->pol.allow_env = cfg->allow_env;
    if (cfg->sandbox) {
        char *t = plat_temp_dir();
        for (i = 0; i < cfg->n_read_dirs; i++) add_dir(&vm->pol.read_paths, &vm->pol.nread, cfg->read_dirs[i]);
        for (i = 0; i < cfg->n_write_dirs; i++) {
            add_dir(&vm->pol.write_paths, &vm->pol.nwrite, cfg->write_dirs[i]);
            add_dir(&vm->pol.read_paths, &vm->pol.nread, cfg->write_dirs[i]);
        }
        if (t) { add_dir(&vm->pol.write_paths, &vm->pol.nwrite, t); add_dir(&vm->pol.read_paths, &vm->pol.nread, t); free(t); }
        vm->pol.allow_read = vm->pol.allow_write = 1;
    }
    vm->pol.timeout = cfg->timeout;
    vm->pol.max_memory = cfg->max_memory;
    vm->pol.max_output = cfg->max_output;
    vm->pol.max_steps = cfg->max_steps;
    vm->has_seed = cfg->has_seed;
    vm->seed = cfg->seed;
    if (cfg->max_memory) gc_set_limit(cfg->max_memory);
    memset(&r, 0, sizeof r);
    r.kind = R_NEW;
    r.vm = vm;
    if (submit(&r) != 0) { free(vm); return NULL; }
    return vm;
}

void waka_free(waka_vm *vm) {
    Req r;
    int i;
    if (!vm) return;
    memset(&r, 0, sizeof r);
    r.kind = R_FREE;
    r.vm = vm;
    if (submit(&r) != 0) return;   /* refuse to free a vm from inside its own callbacks */
    for (i = 0; i < vm->nfns; i++) { free(vm->fns[i]->name); free(vm->fns[i]); }
    free(vm->fns);
    for (i = 0; i < vm->pol.nread; i++) free(vm->pol.read_paths[i]);
    for (i = 0; i < vm->pol.nwrite; i++) free(vm->pol.write_paths[i]);
    free(vm->pol.read_paths);
    free(vm->pol.write_paths);
    free(vm);
}

int waka_reset(waka_vm *vm) {
    Req r;
    if (!vm) return -1;
    memset(&r, 0, sizeof r);
    r.kind = R_RESET;
    r.vm = vm;
    return submit(&r);
}

char *waka_eval_named(waka_vm *vm, const char *code, const char *name, double timeout) {
    Req r;
    int rc;
    if (!vm || !code) return err_json("usage", "waka_eval needs a vm and code");
    memset(&r, 0, sizeof r);
    r.kind = R_EVAL;
    r.vm = vm;
    r.code = code;
    r.name = name;
    r.timeout = timeout;
    rc = submit(&r);
    if (rc == -2) return err_json("usage", "libwaka functions cannot be called from a host function or output handler");
    if (rc != 0) return err_json("internal", "the interpreter thread could not be started");
    return r.result;
}

char *waka_eval(waka_vm *vm, const char *code, double timeout) {
    return waka_eval_named(vm, code, "<embed>", timeout);
}

char *waka_check(const char *code) {
    Req r;
    memset(&r, 0, sizeof r);
    r.kind = R_CHECK;
    r.code = code ? code : "";
    if (submit(&r) != 0) return err_json("internal", "the interpreter thread is not available");
    return r.result;
}

char *waka_format(const char *code) {
    Req r;
    memset(&r, 0, sizeof r);
    r.kind = R_FORMAT;
    r.code = code ? code : "";
    if (submit(&r) != 0) return err_json("internal", "the interpreter thread is not available");
    return r.result;
}

void waka_interrupt(waka_vm *vm) {
    if (vm) vm->pol.interrupt = 1;
}

void waka_set_output_handler(waka_vm *vm, waka_output_fn fn, void *user) {
    if (!vm) return;
    vm->out_fn = fn;
    vm->out_user = user;
}

int waka_register_function(waka_vm *vm, const char *name, waka_host_fn fn, void *user) {
    Req r;
    HostFn *h;
    const char *c;
    if (!vm || !name || !*name || !fn) return -1;
    for (c = name; *c; c++)
        if (!(isalnum((unsigned char)*c) || *c == '_') || (c == name && isdigit((unsigned char)*c))) return -1;
    h = (HostFn *)calloc(1, sizeof *h);
    h->fn = fn;
    h->user = user;
    h->name = wk_strdup(name);
    vm->fns = (HostFn **)realloc(vm->fns, sizeof(HostFn *) * (size_t)(vm->nfns + 1));
    vm->fns[vm->nfns++] = h;
    memset(&r, 0, sizeof r);
    r.kind = R_REGISTER;
    r.vm = vm;
    r.fn = h;
    return submit(&r);
}

/* ── HTTP bridge ── */
static waka_http_fn http_fn;
static void *http_user;

static int http_bridge(void *ud, const char *method, const char *url, char **hdrs, int nh,
                       const char *body, size_t blen, double timeout,
                       int *status, SB *headers, SB *resp_body, char *err, size_t errlen) {
    waka_http_request rq;
    waka_http_response rs;
    int rc;
    (void)ud;
    memset(&rq, 0, sizeof rq);
    memset(&rs, 0, sizeof rs);
    rq.method = method;
    rq.url = url;
    rq.headers = (const char *const *)hdrs;
    rq.n_headers = nh;
    rq.body = body;
    rq.body_len = body ? blen : 0;
    rq.timeout = timeout;
    rc = http_fn(http_user, &rq, &rs);
    *status = rs.status;
    if (rs.headers) sb_puts(headers, rs.headers);
    if (rs.body && rs.body_len) sb_put(resp_body, rs.body, rs.body_len);
    if (rc != 0) snprintf(err, errlen, "%s", rs.error ? rs.error : "request failed");
    free(rs.headers);
    free(rs.body);
    free(rs.error);
    return rc != 0 ? -1 : 0;
}

void waka_set_http_handler(waka_http_fn fn, void *user) {
    http_fn = fn;
    http_user = user;
    g_http_hook_ud = NULL;
    g_http_hook = fn ? http_bridge : NULL;
}

void waka_string_free(char *s) { free(s); }
const char *waka_version(void) { return WAKA_VERSION; }
