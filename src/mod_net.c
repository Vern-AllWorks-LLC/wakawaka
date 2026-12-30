/* mod_net.c — http client, sqlite (loaded at runtime), and the `ai` module (Claude Messages API). */
#include "waka.h"
#include <ctype.h>

#define A0 argn(a, 0, NULL)
#define A1 argn(a, 1, NULL)
#define FN(name) static Value name(Ctx *T, Value self, Args *a)

/* ═══════════════════════════ HTTP response object ═════════════════════ */
static Value resp_getattr(Ctx *T, Value self, Sym *name, int *found);
static void resp_tostr(Ctx *T, Value self, SB *sb) { (void)T; sb_printf(sb, "<Response %lld>", (long long)num_i(map_get_c(AS_NATIVE(self)->data, "status"))); }
static const NativeType RESP_T = { "Response", resp_getattr, NULL, resp_tostr };
FN(resp_text) { (void)T; (void)a; return map_get_c(AS_NATIVE(self)->data, "body"); }
FN(resp_json) { Value b = map_get_c(AS_NATIVE(self)->data, "body"); (void)a; return json_parse(T, AS_STR(b)->data, (size_t)AS_STR(b)->len); }
static Value resp_getattr(Ctx *T, Value self, Sym *name, int *found) {
    Value d = AS_NATIVE(self)->data, out;
    (void)T;
    *found = 1;
    if (!strcmp(name->name, "text")) return mk_builtin_sym(name, resp_text, self);
    if (!strcmp(name->name, "json")) return mk_builtin_sym(name, resp_json, self);
    if (!strcmp(name->name, "ok")) { int64_t s = num_i(map_get_c(d, "status")); return v_bool(s >= 200 && s < 300); }
    if (map_get(NULL, d, name->str, &out)) return out;
    *found = 0;
    return NONEV;
}

/* ═══════════════════════════ transports ═══════════════════════════════ */
typedef struct HttpRes { int status; SB body; SB headers; char err[512]; } HttpRes;
HttpHookFn g_http_hook;
void *g_http_hook_ud;

/* --- libcurl, loaded at runtime --- */
typedef void CURL;
struct curl_slist;
static struct {
    int tried, ok;
    CURL *(*init)(void);
    int (*setopt)(CURL *, int, ...);
    int (*perform)(CURL *);
    int (*getinfo)(CURL *, int, ...);
    void (*cleanup)(CURL *);
    struct curl_slist *(*slist_append)(struct curl_slist *, const char *);
    void (*slist_free)(struct curl_slist *);
    const char *(*strerror)(int);
} cu;
static void curl_load(void) {
    static const char *names[] = {
#ifdef _WIN32
        "libcurl.dll", "libcurl-4.dll", "libcurl-x64.dll",
#elif defined(__APPLE__)
        "/usr/lib/libcurl.4.dylib", "libcurl.4.dylib", "libcurl.dylib",
#else
        "libcurl.so.4", "libcurl-gnutls.so.4", "libcurl-nss.so.4", "libcurl.so",
#endif
        NULL
    };
    int i;
    void *h = NULL;
    if (cu.tried) return;
    cu.tried = 1;
    if (getenv("WAKA_NO_LIBCURL")) return;
    for (i = 0; names[i] && !h; i++) h = plat_dlopen(names[i]);
    if (!h) return;
    *(void **)&cu.init = plat_dlsym(h, "curl_easy_init");
    *(void **)&cu.setopt = plat_dlsym(h, "curl_easy_setopt");
    *(void **)&cu.perform = plat_dlsym(h, "curl_easy_perform");
    *(void **)&cu.getinfo = plat_dlsym(h, "curl_easy_getinfo");
    *(void **)&cu.cleanup = plat_dlsym(h, "curl_easy_cleanup");
    *(void **)&cu.slist_append = plat_dlsym(h, "curl_slist_append");
    *(void **)&cu.slist_free = plat_dlsym(h, "curl_slist_free_all");
    *(void **)&cu.strerror = plat_dlsym(h, "curl_easy_strerror");
    cu.ok = cu.init && cu.setopt && cu.perform && cu.getinfo && cu.cleanup && cu.slist_append && cu.slist_free;
}
static size_t cu_write(char *p, size_t s, size_t n, void *ud) { sb_put((SB *)ud, p, s * n); return s * n; }

static int via_libcurl(const char *method, const char *url, char **hdrs, int nh, const char *body, size_t blen, double timeout, HttpRes *r) {
    CURL *c = cu.init();
    struct curl_slist *sl = NULL;
    int i, rc;
    long code = 0;
    if (!c) return -1;
    cu.setopt(c, 10002, url);                       /* URL */
    cu.setopt(c, 20011, cu_write);                  /* WRITEFUNCTION */
    cu.setopt(c, 10001, (void *)&r->body);          /* WRITEDATA */
    cu.setopt(c, 20079, cu_write);                  /* HEADERFUNCTION */
    cu.setopt(c, 10029, (void *)&r->headers);       /* HEADERDATA */
    cu.setopt(c, 99, 1L);                           /* NOSIGNAL */
    cu.setopt(c, 52, 1L);                           /* FOLLOWLOCATION */
    cu.setopt(c, 68, 10L);                          /* MAXREDIRS */
    cu.setopt(c, 10018, "wakawaka/" WAKA_VERSION);  /* USERAGENT */
    cu.setopt(c, 10102, "");                        /* ACCEPT_ENCODING: all supported */
    if (timeout > 0) cu.setopt(c, 155, (long)(timeout * 1000));  /* TIMEOUT_MS */
    for (i = 0; i < nh; i++) sl = cu.slist_append(sl, hdrs[i]);
    if (sl) cu.setopt(c, 10023, sl);                /* HTTPHEADER */
    if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) {
        cu.setopt(c, 30120, (int64_t)blen);         /* POSTFIELDSIZE_LARGE */
        cu.setopt(c, 10015, body ? body : "");      /* POSTFIELDS */
    }
    if (!strcmp(method, "HEAD")) cu.setopt(c, 44, 1L);
    if (strcmp(method, "GET") && strcmp(method, "POST")) cu.setopt(c, 10036, method);  /* CUSTOMREQUEST */
    rc = cu.perform(c);
    if (rc != 0) snprintf(r->err, sizeof r->err, "%s", cu.strerror ? cu.strerror(rc) : "curl error");
    else { cu.getinfo(c, 0x200002, &code); r->status = (int)code; }
    if (sl) cu.slist_free(sl);
    cu.cleanup(c);
    return rc == 0 ? 0 : 1;
}

/* --- curl command line fallback (secrets go through a config file, not argv) --- */
static void cfg_quote(SB *sb, const char *s) {
    sb_putc(sb, '"');
    for (; *s; s++) { if (*s == '"' || *s == '\\') sb_putc(sb, '\\'); sb_putc(sb, *s); }
    sb_putc(sb, '"');
}
static int via_curl_cli(const char *method, const char *url, char **hdrs, int nh, const char *body, size_t blen, double timeout, HttpRes *r) {
    char *curl = plat_which("curl");
    char *tmp = plat_temp_dir();
    char cfgp[1024], bodyp[1024], hdrp[1024];
    SB cfg;
    int i, n;
    plat_proc_result pr;
    const char *argv[8];
    unsigned int rnd;
    char *hd;
    size_t hl;
    if (!curl) { snprintf(r->err, sizeof r->err, "no HTTPS client available: install curl (or libcurl)"); free(tmp); return -1; }
    plat_random_bytes(&rnd, sizeof rnd);
    snprintf(cfgp, sizeof cfgp, "%s%cwaka-%u.cfg", tmp, PLAT_SEP, rnd);
    snprintf(bodyp, sizeof bodyp, "%s%cwaka-%u.body", tmp, PLAT_SEP, rnd);
    snprintf(hdrp, sizeof hdrp, "%s%cwaka-%u.hdr", tmp, PLAT_SEP, rnd);
    free(tmp);
    sb_init(&cfg);
    sb_puts(&cfg, "silent\nshow-error\nlocation\ncompressed\nurl = "); cfg_quote(&cfg, url);
    sb_puts(&cfg, "\nrequest = "); cfg_quote(&cfg, method);
    sb_puts(&cfg, "\nuser-agent = \"wakawaka/" WAKA_VERSION "\"\ndump-header = "); cfg_quote(&cfg, hdrp);
    sb_putc(&cfg, '\n');
    for (i = 0; i < nh; i++) { sb_puts(&cfg, "header = "); cfg_quote(&cfg, hdrs[i]); sb_putc(&cfg, '\n'); }
    if (timeout > 0) sb_printf(&cfg, "max-time = %g\n", timeout);
    if (body && strcmp(method, "GET")) {
        plat_write_file(bodyp, body, blen, 0);
        sb_puts(&cfg, "data-binary = "); { SB at; sb_init(&at); sb_putc(&at, '@'); sb_puts(&at, bodyp); cfg_quote(&cfg, at.buf); sb_free(&at); }
        sb_putc(&cfg, '\n');
    }
    plat_write_file(cfgp, cfg.buf, cfg.len, 0);
    sb_free(&cfg);
    n = 0;
    argv[n++] = curl;
    argv[n++] = "-K";
    argv[n++] = cfgp;
    argv[n] = NULL;
    plat_run(argv, NULL, NULL, 0, timeout > 0 ? timeout + 5 : 0, 0, 0, &pr);
    plat_remove(cfgp);
    plat_remove(bodyp);
    free(curl);
    hd = plat_read_file(hdrp, &hl);
    plat_remove(hdrp);
    if (pr.status != 0) {
        snprintf(r->err, sizeof r->err, "%.*s", (int)(pr.errlen > 400 ? 400 : pr.errlen), pr.err);
        plat_proc_result_free(&pr);
        free(hd);
        return 1;
    }
    sb_put(&r->body, pr.out, pr.outlen);
    if (hd) {
        /* last status line wins (redirects) */
        char *p = hd, *last = NULL;
        while ((p = strstr(p, "HTTP/")) != NULL) { if (p == hd || p[-1] == '\n') last = p; p++; }
        if (last) { sb_puts(&r->headers, last); r->status = atoi(strchr(last, ' ') ? strchr(last, ' ') + 1 : "0"); }
        free(hd);
    }
    plat_proc_result_free(&pr);
    return 0;
}

/* --- plain http over sockets --- */
static int via_socket(const char *method, const char *url, char **hdrs, int nh, const char *body, size_t blen, double timeout, HttpRes *r) {
    const char *p = url + 7, *slash = strchr(p, '/');
    char host[256], err[256];
    int port = 80, i;
    const char *path = slash ? slash : "/";
    size_t hl = slash ? (size_t)(slash - p) : strlen(p);
    plat_sock s;
    SB req, resp;
    char buf[16384];
    long n;
    char *colon;
    if (hl >= sizeof host) hl = sizeof host - 1;
    memcpy(host, p, hl);
    host[hl] = 0;
    colon = strrchr(host, ':');
    if (colon) { *colon = 0; port = atoi(colon + 1); }
    s = plat_tcp_connect(host, port, timeout, err, sizeof err);
    if (s == PLAT_BADSOCK) { snprintf(r->err, sizeof r->err, "%s", err); return 1; }
    sb_init(&req);
    sb_printf(&req, "%s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\nUser-Agent: wakawaka/" WAKA_VERSION "\r\n", method, path, host);
    for (i = 0; i < nh; i++) sb_printf(&req, "%s\r\n", hdrs[i]);
    if (body && strcmp(method, "GET")) sb_printf(&req, "Content-Length: %zu\r\n", blen);
    sb_puts(&req, "\r\n");
    if (body && strcmp(method, "GET")) sb_put(&req, body, blen);
    plat_sock_send_all(s, req.buf, req.len);
    sb_free(&req);
    sb_init(&resp);
    while ((n = plat_sock_recv(s, buf, sizeof buf, timeout > 0 ? timeout : 60)) > 0) sb_put(&resp, buf, (size_t)n);
    plat_sock_close(s);
    if (!resp.buf) { snprintf(r->err, sizeof r->err, "empty response from %s", host); return 1; }
    {
        char *he = strstr(resp.buf, "\r\n\r\n");
        size_t hlen = he ? (size_t)(he - resp.buf) : resp.len;
        char *bstart = he ? he + 4 : resp.buf + resp.len;
        size_t brem = resp.len - (size_t)(bstart - resp.buf);
        sb_put(&r->headers, resp.buf, hlen);
        r->status = atoi(strchr(resp.buf, ' ') ? strchr(resp.buf, ' ') + 1 : "0");
        if (r->headers.buf && (strstr(r->headers.buf, "chunked") || strstr(r->headers.buf, "Chunked"))) {
            char *q = bstart, *end = bstart + brem;
            while (q < end) {
                long sz = strtol(q, NULL, 16);
                char *nl = strstr(q, "\r\n");
                if (!nl || sz <= 0) break;
                q = nl + 2;
                if (q + sz > end) sz = (long)(end - q);
                sb_put(&r->body, q, (size_t)sz);
                q += sz + 2;
            }
        } else sb_put(&r->body, bstart, brem);
    }
    sb_free(&resp);
    return 0;
}

static Value parse_headers(Ctx *T, SB *h) {
    Value m = map_new();
    char *s = h->buf, *line;
    if (!s) return m;
    /* keep only the final response's headers */
    {
        char *p = s, *last = s;
        while ((p = strstr(p, "\nHTTP/")) != NULL) { last = p + 1; p++; }
        s = last;
    }
    line = s;
    while (line && *line) {
        char *nl = strchr(line, '\n'), *colon;
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        if (len && line[len - 1] == '\r') len--;
        colon = memchr(line, ':', len);
        if (colon && strncmp(line, "HTTP/", 5)) {
            SB k;
            size_t i, kl = (size_t)(colon - line);
            const char *v = colon + 1;
            sb_init(&k);
            for (i = 0; i < kl; i++) sb_putc(&k, (char)tolower((unsigned char)line[i]));
            while (*v == ' ' && v < line + len) v++;
            map_set(T, m, str_new(k.buf, k.len), str_new(v, (size_t)(line + len - v)));
            sb_free(&k);
        }
        line = nl ? nl + 1 : NULL;
    }
    return m;
}

Value http_request(Ctx *T, const char *method, const char *url, Value headers, const char *body, size_t blen, double timeout) {
    HttpRes r;
    char **hv = NULL;
    int nh = 0, rc, i;
    Value out, data;
    if (policy_check(T, "net", url) < 0) return NONEV;
    if (strncmp(url, "http://", 7) && strncmp(url, "https://", 8))
        return rt_error_kind(T, "value", "http: URL must start with http:// or https:// (got \"%.80s\")", url);
    if (headers.t == T_MAP) {
        Value k, v;
        int64_t pos = 0;
        hv = (char **)malloc(sizeof(char *) * (size_t)(AS_MAP(headers)->len + 1));
        while (map_iter(headers, &pos, &k, &v)) {
            SB h;
            sb_init(&h);
            value_str(T, k, &h);
            sb_puts(&h, ": ");
            value_str(T, v, &h);
            hv[nh++] = sb_take(&h);
        }
    }
    memset(&r, 0, sizeof r);
    sb_init(&r.body);
    sb_init(&r.headers);
    if (timeout <= 0) timeout = 120;
    if (T->I->policy && T->I->policy->timeout > 0 && timeout > T->I->policy->timeout) timeout = T->I->policy->timeout;
    BLOCKING_BEGIN(T);
    if (g_http_hook) rc = g_http_hook(g_http_hook_ud, method, url, hv, nh, body, blen, timeout, &r.status, &r.headers, &r.body, r.err, sizeof r.err);
    else if (!strncmp(url, "http://", 7)) rc = via_socket(method, url, hv, nh, body, blen, timeout, &r);
    else {
        curl_load();
        if (cu.ok) rc = via_libcurl(method, url, hv, nh, body, blen, timeout, &r);
        else rc = via_curl_cli(method, url, hv, nh, body, blen, timeout, &r);
    }
    BLOCKING_END(T);
    for (i = 0; i < nh; i++) free(hv[i]);
    free(hv);
    if (rc != 0) {
        sb_free(&r.body); sb_free(&r.headers);
        return rt_error_kind(T, "io", "HTTP %s %s failed: %s", method, url, r.err[0] ? r.err : "unknown error");
    }
    data = map_new();
    map_set_c(data, "status", v_int(r.status));
    map_set_c(data, "body", str_new(r.body.buf ? r.body.buf : "", r.body.len));
    map_set_c(data, "headers", parse_headers(T, &r.headers));
    map_set_c(data, "url", str_c(url));
    sb_free(&r.body); sb_free(&r.headers);
    out = native_new(&RESP_T, NULL);
    AS_NATIVE(out)->data = data;
    return out;
}

static Value do_http(Ctx *T, Args *a, const char *method, int has_body) {
    const char *url = arg_str(T, a, 0, "url", NULL);
    Value hdr = kwarg(a, "headers"), bodyv = has_body ? argn(a, 1, "body") : kwarg(a, "body");
    double timeout = arg_float(T, a, 99, "timeout", 60);
    Value jsonv = kwarg(a, "json");
    SB b;
    Value r;
    CHECK(T);
    if (!url) return rt_error_kind(T, "type", "http.%s needs a URL", method);
    if (hdr.t == T_NONE && has_body && a->argc > 2) hdr = a->argv[2];
    if (hdr.t == T_NONE && !has_body && a->argc > 1) hdr = a->argv[1];
    sb_init(&b);
    if (jsonv.aux != 1 && jsonv.t != T_NONE) bodyv = jsonv;
    if (bodyv.t == T_MAP || bodyv.t == T_LIST || bodyv.t == T_INST) {
        json_write(T, bodyv, &b, -1, 0, 0);
        CHECK(T);
        if (hdr.t != T_MAP) hdr = map_new();
        { Value ct; if (!map_get(NULL, hdr, str_c("Content-Type"), &ct) && !map_get(NULL, hdr, str_c("content-type"), &ct)) { Value h2 = map_new(), k, v; int64_t pos = 0; while (map_iter(hdr, &pos, &k, &v)) map_set(T, h2, k, v); map_set_c(h2, "Content-Type", str_c("application/json")); hdr = h2; } }
    } else if (bodyv.t != T_NONE) value_str(T, bodyv, &b);
    r = http_request(T, method, url, hdr, (has_body || bodyv.t != T_NONE) ? (b.buf ? b.buf : "") : NULL, b.len, timeout);
    sb_free(&b);
    return r;
}
FN(http_get) { (void)self; return do_http(T, a, "GET", 0); }
FN(http_post) { (void)self; return do_http(T, a, "POST", 1); }
FN(http_put) { (void)self; return do_http(T, a, "PUT", 1); }
FN(http_patch) { (void)self; return do_http(T, a, "PATCH", 1); }
FN(http_delete) { (void)self; return do_http(T, a, "DELETE", 0); }
FN(http_request_fn) {
    const char *method = arg_str(T, a, 0, "method", "GET");
    Args b = *a;
    char m[16];
    size_t i;
    (void)self;
    CHECK(T);
    for (i = 0; i < sizeof m - 1 && method[i]; i++) m[i] = (char)toupper((unsigned char)method[i]);
    m[i] = 0;
    b.argc = a->argc > 0 ? a->argc - 1 : 0;
    b.argv = a->argv + 1;
    return do_http(T, &b, m, strcmp(m, "GET") && strcmp(m, "DELETE") && strcmp(m, "HEAD"));
}
FN(http_encode) {
    const char *s = arg_str(T, a, 0, NULL, "");
    SB sb;
    (void)self;
    sb_init(&sb);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || strchr("-_.~", c)) sb_putc(&sb, (char)c);
        else sb_printf(&sb, "%%%02X", c);
    }
    return str_from_sb(&sb);
}
FN(http_query) {
    Value m = A0, k, v;
    int64_t pos = 0;
    SB sb;
    int first = 1;
    (void)self;
    if (m.t != T_MAP) return rt_error_kind(T, "type", "http.query expects a map");
    sb_init(&sb);
    while (map_iter(m, &pos, &k, &v)) {
        Value parts[2];
        int j;
        if (!first) sb_putc(&sb, '&');
        first = 0;
        parts[0] = to_str(T, k); parts[1] = to_str(T, v);
        for (j = 0; j < 2; j++) {
            const char *s = AS_STR(parts[j])->data;
            if (j) sb_putc(&sb, '=');
            for (; *s; s++) {
                unsigned char c = (unsigned char)*s;
                if (isalnum(c) || strchr("-_.~", c)) sb_putc(&sb, (char)c);
                else sb_printf(&sb, "%%%02X", c);
            }
        }
    }
    return str_from_sb(&sb);
}

/* ═══════════════════════════ SQLite (runtime-loaded) ══════════════════ */
typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;
static struct {
    int tried, ok;
    int (*open)(const char *, sqlite3 **);
    int (*close)(sqlite3 *);
    int (*prepare)(sqlite3 *, const char *, int, sqlite3_stmt **, const char **);
    int (*bind_int64)(sqlite3_stmt *, int, int64_t);
    int (*bind_double)(sqlite3_stmt *, int, double);
    int (*bind_text)(sqlite3_stmt *, int, const char *, int, void (*)(void *));
    int (*bind_null)(sqlite3_stmt *, int);
    int (*bind_count)(sqlite3_stmt *);
    int (*step)(sqlite3_stmt *);
    int (*column_count)(sqlite3_stmt *);
    const char *(*column_name)(sqlite3_stmt *, int);
    int (*column_type)(sqlite3_stmt *, int);
    int64_t (*column_int64)(sqlite3_stmt *, int);
    double (*column_double)(sqlite3_stmt *, int);
    const unsigned char *(*column_text)(sqlite3_stmt *, int);
    int (*column_bytes)(sqlite3_stmt *, int);
    int (*finalize)(sqlite3_stmt *);
    const char *(*errmsg)(sqlite3 *);
    int (*changes)(sqlite3 *);
    int64_t (*last_rowid)(sqlite3 *);
    int (*busy_timeout)(sqlite3 *, int);
} sq;

static int sqlite_load(void) {
    static const char *names[] = {
#ifdef _WIN32
        "winsqlite3.dll", "sqlite3.dll",
#elif defined(__APPLE__)
        "/usr/lib/libsqlite3.dylib", "libsqlite3.dylib", "libsqlite3.0.dylib",
#else
        "libsqlite3.so.0", "libsqlite3.so",
#endif
        NULL
    };
    int i;
    void *h = NULL;
    const char *env = getenv("WAKA_SQLITE");
    if (sq.tried) return sq.ok;
    sq.tried = 1;
    if (env) h = plat_dlopen(env);
    for (i = 0; names[i] && !h; i++) h = plat_dlopen(names[i]);
    if (!h) return 0;
#define SQ(f, n) *(void **)&sq.f = plat_dlsym(h, n)
    SQ(open, "sqlite3_open"); SQ(close, "sqlite3_close"); SQ(prepare, "sqlite3_prepare_v2");
    SQ(bind_int64, "sqlite3_bind_int64"); SQ(bind_double, "sqlite3_bind_double"); SQ(bind_text, "sqlite3_bind_text");
    SQ(bind_null, "sqlite3_bind_null"); SQ(bind_count, "sqlite3_bind_parameter_count"); SQ(step, "sqlite3_step");
    SQ(column_count, "sqlite3_column_count"); SQ(column_name, "sqlite3_column_name"); SQ(column_type, "sqlite3_column_type");
    SQ(column_int64, "sqlite3_column_int64"); SQ(column_double, "sqlite3_column_double"); SQ(column_text, "sqlite3_column_text");
    SQ(column_bytes, "sqlite3_column_bytes"); SQ(finalize, "sqlite3_finalize"); SQ(errmsg, "sqlite3_errmsg");
    SQ(changes, "sqlite3_changes"); SQ(last_rowid, "sqlite3_last_insert_rowid"); SQ(busy_timeout, "sqlite3_busy_timeout");
#undef SQ
    sq.ok = sq.open && sq.prepare && sq.step && sq.finalize && sq.column_text && sq.bind_text;
    return sq.ok;
}

/* SqlQuery value */
static Value sqlq_getattr(Ctx *T, Value self, Sym *name, int *found) {
    Value d = AS_NATIVE(self)->data;
    (void)T;
    *found = 1;
    if (!strcmp(name->name, "sql")) return map_get_c(d, "sql");
    if (!strcmp(name->name, "params")) return map_get_c(d, "params");
    *found = 0;
    return NONEV;
}
static void sqlq_tostr(Ctx *T, Value self, SB *sb) { (void)T; sb_puts(sb, "@sql`"); sb_puts(sb, cstr(map_get_c(AS_NATIVE(self)->data, "sql"))); sb_putc(sb, '`'); }
static const NativeType SQLQ_T = { "SqlQuery", sqlq_getattr, NULL, sqlq_tostr };
Value sql_query_value(Ctx *T, Value text, Value params) {
    Value d = map_new(), q;
    (void)T;
    map_set_c(d, "sql", text);
    map_set_c(d, "params", params);
    q = native_new(&SQLQ_T, NULL);
    AS_NATIVE(q)->data = d;
    return q;
}

typedef struct DbH { sqlite3 *db; } DbH;
static void db_fin(void *p) { DbH *h = (DbH *)p; if (h->db && sq.close) sq.close(h->db); free(h); }
static Value db_getattr(Ctx *T, Value self, Sym *name, int *found);
static void db_tostr(Ctx *T, Value self, SB *sb) { (void)T; sb_printf(sb, "<Database %s>", cstr(AS_NATIVE(self)->data)); }
static const NativeType DB_T = { "Database", db_getattr, db_fin, db_tostr };

static int bind_value(Ctx *T, sqlite3_stmt *st, int i, Value v) {
    if (v.t == T_SOME) v = AS_BOX(v)->v;
    switch (v.t) {
    case T_NONE: return sq.bind_null(st, i);
    case T_BOOL: case T_INT: return sq.bind_int64(st, i, v.u.i);
    case T_FLOAT: return sq.bind_double(st, i, v.u.f);
    case T_STR: return sq.bind_text(st, i, AS_STR(v)->data, (int)AS_STR(v)->len, (void (*)(void *))(intptr_t)-1);
    default: {
        Value s;
        if (v.t == T_MAP || v.t == T_LIST) { SB sb; sb_init(&sb); json_write(T, v, &sb, -1, 0, 0); s = str_from_sb(&sb); }
        else s = to_str(T, v);
        return sq.bind_text(st, i, AS_STR(s)->data, (int)AS_STR(s)->len, (void (*)(void *))(intptr_t)-1);
    }
    }
}

/* run SQL (possibly multiple statements). rows != NULL collects rows of the last statement */
static int64_t db_run(Ctx *T, DbH *h, Value q, Value extra_params, Value *rows) {
    const char *sql, *tail;
    Value params;
    int pidx = 0;
    int64_t changes = 0;
    if (!h->db) { rt_error_kind(T, "io", "database is closed"); return -1; }
    if (q.t == T_NATIVE && AS_NATIVE(q)->type == &SQLQ_T) {
        sql = cstr(map_get_c(AS_NATIVE(q)->data, "sql"));
        params = map_get_c(AS_NATIVE(q)->data, "params");
    } else if (q.t == T_STR) {
        sql = AS_STR(q)->data;
        params = extra_params;
    } else { rt_error_kind(T, "type", "expected an @sql`...` query or a SQL string, got %s", type_name(q)); return -1; }
    if (params.t != T_LIST) params = list_new(0);
    if (rows) *rows = list_new(8);
    tail = sql;
    while (tail && *tail) {
        sqlite3_stmt *st = NULL;
        int rc, np, k, ncol;
        const char *next = NULL;
        while (*tail && isspace((unsigned char)*tail)) tail++;
        if (!*tail) break;
        rc = sq.prepare(h->db, tail, -1, &st, &next);
        if (rc != 0) { rt_error_kind(T, "io", "SQL error: %s", sq.errmsg(h->db)); return -1; }
        if (!st) { tail = next; continue; }
        np = sq.bind_count ? sq.bind_count(st) : 0;
        for (k = 1; k <= np; k++) {
            if (pidx >= AS_LIST(params)->len) { sq.finalize(st); rt_error_kind(T, "value", "SQL statement needs more parameters than were given"); return -1; }
            bind_value(T, st, k, AS_LIST(params)->items[pidx++]);
        }
        if (rows) *rows = list_new(8);
        ncol = sq.column_count(st);
        BLOCKING_BEGIN(T);
        rc = sq.step(st);
        BLOCKING_END(T);
        while (rc == 100 /* SQLITE_ROW */) {
            if (rows) {
                Value row = map_new();
                for (k = 0; k < ncol; k++) {
                    Value v;
                    switch (sq.column_type(st, k)) {
                    case 1: v = v_int(sq.column_int64(st, k)); break;
                    case 2: v = v_float(sq.column_double(st, k)); break;
                    case 5: v = v_none(); break;
                    default: v = str_new((const char *)sq.column_text(st, k), (size_t)sq.column_bytes(st, k)); break;
                    }
                    map_set(T, row, str_c(sq.column_name(st, k)), v);
                }
                list_push(*rows, row);
            }
            rc = sq.step(st);
        }
        if (rc != 101 /* SQLITE_DONE */) {
            rt_error_kind(T, "io", "SQL error: %s", sq.errmsg(h->db));
            sq.finalize(st);
            return -1;
        }
        changes = sq.changes ? sq.changes(h->db) : 0;
        sq.finalize(st);
        tail = next;
    }
    return changes;
}
static DbH *db_of(Value self) { return (DbH *)AS_NATIVE(self)->ptr; }
static Value rest_params(Args *a, int from) {
    Value l = list_new(4);
    int i;
    if (a->argc == from + 1 && a->argv[from].t == T_LIST) return a->argv[from];
    for (i = from; i < a->argc; i++) list_push(l, a->argv[i]);
    return l;
}
FN(db_query) { Value rows; if (db_run(T, db_of(self), A0, rest_params(a, 1), &rows) < 0) return NONEV; return rows; }
FN(db_exec) { int64_t n = db_run(T, db_of(self), A0, rest_params(a, 1), NULL); if (n < 0) return NONEV; return v_int(n); }
FN(db_one) { Value rows; if (db_run(T, db_of(self), A0, rest_params(a, 1), &rows) < 0) return NONEV; return AS_LIST(rows)->len ? AS_LIST(rows)->items[0] : NONEV; }
FN(db_lastId) { (void)T; (void)a; return v_int(sq.last_rowid ? sq.last_rowid(db_of(self)->db) : 0); }
FN(db_close) { DbH *h = db_of(self); (void)T; (void)a; if (h->db) { sq.close(h->db); h->db = NULL; } return NONEV; }
FN(db_transaction) {
    DbH *h = db_of(self);
    Value r;
    if (db_run(T, h, str_c("BEGIN"), list_new(0), NULL) < 0) return NONEV;
    r = call1(T, A0, self);
    if (T->sig == SIG_ERROR || T->sig == SIG_PANIC || T->sig == SIG_EXIT) {
        Sig s = T->sig;
        Value sv = T->sigval, em = T->errmsg;
        T->sig = SIG_NONE;
        db_run(T, h, str_c("ROLLBACK"), list_new(0), NULL);
        T->sig = s; T->sigval = sv; T->errmsg = em;
        return NONEV;
    }
    if (db_run(T, h, str_c("COMMIT"), list_new(0), NULL) < 0) return NONEV;
    return r;
}
static Value db_getattr(Ctx *T, Value self, Sym *name, int *found) {
    static const struct { const char *n; BuiltinFn f; } tab[] = {
        {"query", db_query}, {"exec", db_exec}, {"execute", db_exec}, {"one", db_one}, {"queryOne", db_one},
        {"lastInsertId", db_lastId}, {"close", db_close}, {"transaction", db_transaction}, {NULL, NULL}
    };
    int i;
    (void)T;
    for (i = 0; tab[i].n; i++) if (!strcmp(tab[i].n, name->name)) { *found = 1; return mk_builtin_sym(name, tab[i].f, self); }
    *found = 0;
    return NONEV;
}
FN(sql_connect) {
    const char *url = arg_str(T, a, 0, "url", ":memory:"), *path;
    DbH *h;
    sqlite3 *db = NULL;
    Value v;
    (void)self;
    CHECK(T);
    if (!sqlite_load())
        return rt_error_kind(T, "io", "SQLite is not available: install the sqlite3 shared library (libsqlite3) or set WAKA_SQLITE to its path");
    path = !strncmp(url, "sqlite://", 9) ? url + 9 : !strncmp(url, "sqlite:", 7) ? url + 7 : url;
    if (strcmp(path, ":memory:") && policy_path(T, path, 1) < 0) return NONEV;
    if (sq.open(path, &db) != 0) { Value e = rt_error_kind(T, "io", "cannot open database '%s': %s", path, db ? sq.errmsg(db) : "?"); if (db) sq.close(db); return e; }
    if (sq.busy_timeout) sq.busy_timeout(db, 5000);
    h = (DbH *)calloc(1, sizeof *h);
    h->db = db;
    v = native_new(&DB_T, h);
    AS_NATIVE(v)->data = str_c(path);
    return v;
}

/* ═══════════════════════════ ai (Claude Messages API) ═════════════════ */
#define AI_DEFAULT_MODEL "claude-opus-5-5"
#define AI_API_VERSION "2026-10-21"

static Value ai_resp_getattr(Ctx *T, Value self, Sym *name, int *found) {
    Value d = AS_NATIVE(self)->data, out;
    (void)T;
    *found = map_get(NULL, d, name->str, &out);
    return *found ? out : NONEV;
}
static void ai_resp_tostr(Ctx *T, Value self, SB *sb) { value_str(T, map_get_c(AS_NATIVE(self)->data, "text"), sb); }
static const NativeType AIRESP_T = { "AiResponse", ai_resp_getattr, NULL, ai_resp_tostr };

static const char *ai_base_url(void) { const char *b = getenv("ANTHROPIC_BASE_URL"); return b && *b ? b : "https://api.anthropic.com"; }

static Value ai_headers(Ctx *T, int fallback, const char *key_override) {
    Value h = map_new();
    char *key = key_override ? wk_strdup(key_override) : plat_getenv_dup("ANTHROPIC_API_KEY"), *tok = NULL;
    map_set_c(h, "content-type", str_c("application/json"));
    map_set_c(h, "anthropic-version", str_c(AI_API_VERSION));
    if (fallback) map_set_c(h, "anthropic-beta", str_c("server-side-fallback-2026-07-01"));
    if (key && *key) map_set_c(h, "x-api-key", str_c(key));
    else {
        tok = plat_getenv_dup("ANTHROPIC_AUTH_TOKEN");
        if (tok && *tok) map_set_c(h, "authorization", str_fmt("Bearer %s", tok));
        else {
            /* reuse a browser sign-in from `ant auth login` if the CLI is installed */
            char *ant = plat_which("ant");
            if (ant) {
                const char *argv[5];
                plat_proc_result r;
                argv[0] = ant; argv[1] = "auth"; argv[2] = "print-credentials"; argv[3] = "--access-token"; argv[4] = NULL;
                BLOCKING_BEGIN(T);
                plat_run(argv, NULL, NULL, 0, 20, 0, 0, &r);
                BLOCKING_END(T);
                if (r.status == 0 && r.outlen > 0) {
                    size_t n = r.outlen;
                    while (n && (r.out[n - 1] == '\n' || r.out[n - 1] == '\r' || r.out[n - 1] == ' ')) n--;
                    if (n) { Value t = str_new(r.out, n); map_set_c(h, "authorization", str_fmt("Bearer %s", AS_STR(t)->data)); }
                }
                plat_proc_result_free(&r);
                free(ant);
            }
        }
    }
    free(key);
    free(tok);
    if (map_get_c(h, "x-api-key").t == T_NONE && map_get_c(h, "authorization").t == T_NONE) {
        rt_error_kind(T, "permission", "ai: no Claude credentials found. Run `ant auth login` (browser sign-in), or set ANTHROPIC_API_KEY");
        return NONEV;
    }
    return h;
}

/* build a response object from the API's JSON */
static Value ai_make_resp(Ctx *T, Value j) {
    Value d = map_new(), content = map_get_c(j, "content"), texts = list_new(2), calls = list_new(0);
    SB text;
    int64_t i;
    sb_init(&text);
    if (content.t == T_LIST) {
        for (i = 0; i < AS_LIST(content)->len; i++) {
            Value blk = AS_LIST(content)->items[i], ty = map_get_c(blk, "type");
            if (str_eq_c(ty, "text")) {
                Value t = map_get_c(blk, "text");
                if (text.len) sb_putc(&text, '\n');
                sb_puts(&text, cstr(t));
                list_push(texts, t);
            } else if (str_eq_c(ty, "tool_use")) list_push(calls, blk);
        }
    }
    map_set_c(d, "text", str_from_sb(&text));
    map_set_c(d, "stop_reason", map_get_c(j, "stop_reason"));
    map_set_c(d, "stopReason", map_get_c(j, "stop_reason"));
    map_set_c(d, "model", map_get_c(j, "model"));
    map_set_c(d, "id", map_get_c(j, "id"));
    map_set_c(d, "usage", map_get_c(j, "usage"));
    map_set_c(d, "content", content);
    map_set_c(d, "toolCalls", calls);
    map_set_c(d, "raw", j);
    (void)T;
    {
        Value r = native_new(&AIRESP_T, NULL);
        AS_NATIVE(r)->data = d;
        return r;
    }
}

static const char *g_key_override, *g_base_override;
static Value ai_post(Ctx *T, Value body, int fallback) {
    SB b, url;
    Value hdr, resp, d, st, j;
    if (policy_check(T, "net", "api.anthropic.com") < 0) return NONEV;
    hdr = ai_headers(T, fallback, g_key_override);
    CHECK(T);
    sb_init(&b);
    json_write(T, body, &b, -1, 0, 0);
    CHECK(T);
    sb_init(&url);
    sb_puts(&url, g_base_override ? g_base_override : ai_base_url());
    sb_puts(&url, "/v1/messages");
    resp = http_request(T, "POST", url.buf, hdr, b.buf, b.len, 600);
    sb_free(&b);
    sb_free(&url);
    CHECK(T);
    d = AS_NATIVE(resp)->data;
    st = map_get_c(d, "status");
    j = map_get_c(d, "body");
    if (st.u.i < 200 || st.u.i >= 300) {
        Value parsed = json_parse(T, AS_STR(j)->data, (size_t)AS_STR(j)->len);
        const char *msg = AS_STR(j)->data;
        if (!T->sig && parsed.t == T_MAP) {
            Value e = map_get_c(parsed, "error");
            if (e.t == T_MAP) msg = cstr(map_get_c(e, "message"));
        }
        T->sig = SIG_NONE;
        return rt_error_kind(T, "io", "Claude API error (HTTP %lld): %.500s", (long long)st.u.i, msg);
    }
    j = json_parse(T, AS_STR(j)->data, (size_t)AS_STR(j)->len);
    CHECK(T);
    return j;
}

static const char *g_model_override;
static Value ai_base_body(Ctx *T, Args *a, Value messages) {
    Value body = map_new(), v;
    const char *model = g_model_override ? g_model_override : arg_str(T, a, 99, "model", AI_DEFAULT_MODEL);
    map_set_c(body, "model", str_c(model));
    map_set_c(body, "max_tokens", v_int(arg_int(T, a, 99, "max_tokens", arg_int(T, a, 99, "maxTokens", 16000))));
    map_set_c(body, "messages", messages);
    v = kwarg(a, "system");
    if (v.t == T_STR) map_set_c(body, "system", v);
    v = kwarg(a, "effort");
    if (v.t == T_STR) { Value oc = map_new(); map_set_c(oc, "effort", v); map_set_c(body, "output_config", oc); }
    v = kwarg(a, "thinking");
    if (v.t == T_STR && !strcmp(AS_STR(v)->data, "summarized")) { Value th = map_new(); map_set_c(th, "type", str_c("adaptive")); map_set_c(th, "display", str_c("summarized")); map_set_c(body, "thinking", th); }
    v = kwarg(a, "schema");
    if (v.t == T_MAP) {
        Value oc = map_get_c(body, "output_config"), fmt = map_new();
        if (oc.t != T_MAP) { oc = map_new(); map_set_c(body, "output_config", oc); }
        map_set_c(fmt, "type", str_c("json_schema"));
        map_set_c(fmt, "schema", v);
        map_set_c(oc, "format", fmt);
    }
    if (truthy(kwarg(a, "fallback")) || kwarg(a, "fallback").aux == 1) {
        if (!strncmp(model, "claude-opus-5", 13) || !strncmp(model, "claude-fable-5", 14) || !strncmp(model, "claude-sonnet-5-5", 17))
            map_set_c(body, "fallbacks", str_c("default"));
    }
    return body;
}

static Value user_msg(Value content) {
    Value m = map_new();
    map_set_c(m, "role", str_c("user"));
    map_set_c(m, "content", content);
    return m;
}

static Value ai_finish(Ctx *T, Value j) {
    Value r = ai_make_resp(T, j);
    Value sr = map_get_c(j, "stop_reason");
    if (str_eq_c(sr, "refusal")) {
        /* surface refusals as a normal response with refused=true; text may be empty */
        map_set_c(AS_NATIVE(r)->data, "refused", v_bool(1));
    } else map_set_c(AS_NATIVE(r)->data, "refused", v_bool(0));
    return r;
}


/* ═══════════════════════════ other providers (OpenAI-compatible) ══════ */
typedef struct Prov { const char *name; const char *base; const char *env1, *env2; const char *model; } Prov;
static const Prov PROVS[] = {
    { "anthropic", NULL, "ANTHROPIC_API_KEY", NULL, AI_DEFAULT_MODEL },
    { "openai", "https://api.openai.com/v1", "OPENAI_API_KEY", NULL, NULL },
    { "xai", "https://api.x.ai/v1", "XAI_API_KEY", NULL, "grok-4.7" },
    { "deepseek", "https://api.deepseek.com", "DEEPSEEK_API_KEY", NULL, "deepseek-v4-pro" },
    { "moonshot", "https://api.moonshot.ai/v1", "MOONSHOT_API_KEY", NULL, "kimi-k3" },
    { "glm", "https://api.z.ai/api/paas/v4", "ZAI_API_KEY", "ZHIPUAI_API_KEY", "glm-5.4" },
    { "openrouter", "https://openrouter.ai/api/v1", "OPENROUTER_API_KEY", NULL, NULL },
    { "openai-compatible", NULL, "OPENAI_API_KEY", NULL, NULL },
    { NULL, NULL, NULL, NULL, NULL }
};
static Value ai_cfg;   /* ai.configure() settings (rooted map) */

static Value cfg_get(const char *k) { return ai_cfg.t == T_MAP ? map_get_c(ai_cfg, k) : v_none(); }

typedef struct ProvSel { const Prov *p; char *model, *key, *base; } ProvSel;

static int resolve_provider(Ctx *T, Args *a, ProvSel *ps) {
    Value v = kwarg(a, "provider");
    const char *name = NULL;
    char *envp = plat_getenv_dup("WAKA_AI_PROVIDER");
    int i;
    memset(ps, 0, sizeof *ps);
    if (v.t == T_STR) name = AS_STR(v)->data;
    else if (cfg_get("provider").t == T_STR) name = cstr(cfg_get("provider"));
    else if (envp && *envp) name = envp;
    else name = "anthropic";
    if (!strcmp(name, "claude")) name = "anthropic";
    else if (!strcmp(name, "grok")) name = "xai";
    else if (!strcmp(name, "zai") || !strcmp(name, "zhipu") || !strcmp(name, "zhipuai")) name = "glm";
    else if (!strcmp(name, "kimi")) name = "moonshot";
    for (i = 0; PROVS[i].name; i++) if (!strcmp(PROVS[i].name, name)) ps->p = &PROVS[i];
    if (!ps->p) {
        rt_error_kind(T, "value", "ai: unknown provider '%s' (anthropic, openai, xai, deepseek, moonshot, glm, openrouter, openai-compatible)", name);
        free(envp);
        return -1;
    }
    free(envp);
    /* model */
    v = kwarg(a, "model");
    if (v.t == T_STR) ps->model = wk_strdup(AS_STR(v)->data);
    else if (cfg_get("model").t == T_STR) ps->model = wk_strdup(cstr(cfg_get("model")));
    else if (ps->p->model) ps->model = wk_strdup(ps->p->model);
    /* key */
    v = kwarg(a, "api_key");
    if (v.t == T_STR) ps->key = wk_strdup(AS_STR(v)->data);
    else if (cfg_get("api_key").t == T_STR) ps->key = wk_strdup(cstr(cfg_get("api_key")));
    else {
        if (ps->p->env1) ps->key = plat_getenv_dup(ps->p->env1);
        if ((!ps->key || !*ps->key) && ps->p->env2) { free(ps->key); ps->key = plat_getenv_dup(ps->p->env2); }
        if (ps->key && !*ps->key) { free(ps->key); ps->key = NULL; }
    }
    /* base url */
    v = kwarg(a, "base_url");
    if (v.t == T_STR) ps->base = wk_strdup(AS_STR(v)->data);
    else if (cfg_get("base_url").t == T_STR) ps->base = wk_strdup(cstr(cfg_get("base_url")));
    else if (ps->p->base) ps->base = wk_strdup(ps->p->base);
    if (strcmp(ps->p->name, "anthropic")) {
        if (!ps->model) { rt_error_kind(T, "value", "ai: provider '%s' needs a model (pass model: \"...\")", ps->p->name); return -1; }
        if (!ps->base) { rt_error_kind(T, "value", "ai: provider '%s' needs base_url:", ps->p->name); return -1; }
        if (!ps->key) {
            rt_error_kind(T, "permission", "ai: no API key for provider '%s'; set %s%s%s or pass api_key:", ps->p->name,
                          ps->p->env1, ps->p->env2 ? " or " : "", ps->p->env2 ? ps->p->env2 : "");
            return -1;
        }
    }
    return 0;
}
static void provsel_free(ProvSel *ps) { free(ps->model); free(ps->key); free(ps->base); }

static Value oa_post(Ctx *T, ProvSel *ps, Value body) {
    SB b, url;
    Value hdr = map_new(), resp, d, st, j;
    if (policy_check(T, "net", ps->base) < 0) return NONEV;
    map_set_c(hdr, "content-type", str_c("application/json"));
    map_set_c(hdr, "authorization", str_fmt("Bearer %s", ps->key));
    if (!strcmp(ps->p->name, "openrouter")) map_set_c(hdr, "x-title", str_c("WakaWaka"));
    sb_init(&b);
    json_write(T, body, &b, -1, 0, 0);
    CHECK(T);
    sb_init(&url);
    sb_puts(&url, ps->base);
    while (url.len && url.buf[url.len - 1] == '/') url.buf[--url.len] = 0;
    sb_puts(&url, "/chat/completions");
    resp = http_request(T, "POST", url.buf, hdr, b.buf, b.len, 600);
    sb_free(&b);
    sb_free(&url);
    CHECK(T);
    d = AS_NATIVE(resp)->data;
    st = map_get_c(d, "status");
    j = map_get_c(d, "body");
    if (st.u.i < 200 || st.u.i >= 300) {
        Value parsed = json_parse(T, AS_STR(j)->data, (size_t)AS_STR(j)->len);
        const char *msg = AS_STR(j)->data;
        if (!T->sig && parsed.t == T_MAP) {
            Value e = map_get_c(parsed, "error");
            if (e.t == T_MAP) msg = cstr(map_get_c(e, "message"));
            else if (e.t == T_STR) msg = AS_STR(e)->data;
        }
        T->sig = SIG_NONE;
        return rt_error_kind(T, "io", "%s API error (HTTP %lld): %.500s", ps->p->name, (long long)st.u.i, msg);
    }
    j = json_parse(T, AS_STR(j)->data, (size_t)AS_STR(j)->len);
    CHECK(T);
    if (map_get_c(j, "choices").t != T_LIST || AS_LIST(map_get_c(j, "choices"))->len == 0) {
        Value e = map_get_c(j, "error");
        return rt_error_kind(T, "io", "%s API returned no choices%s%s", ps->p->name, e.t == T_MAP ? ": " : "", e.t == T_MAP ? cstr(map_get_c(e, "message")) : "");
    }
    return j;
}

static Value oa_message(Value j) { return map_get_c(AS_LIST(map_get_c(j, "choices"))->items[0], "message"); }

/* normalise an OpenAI-style completion into the same response shape as Claude's */
static Value oa_make_resp(Ctx *T, Value j) {
    Value d = map_new(), msg = oa_message(j), ch = AS_LIST(map_get_c(j, "choices"))->items[0];
    Value fr = map_get_c(ch, "finish_reason"), usage = map_get_c(j, "usage"), nu = map_new(), calls = list_new(2), tc, content;
    const char *f = fr.t == T_STR ? AS_STR(fr)->data : "";
    const char *sr = !strcmp(f, "stop") ? "end_turn" : !strcmp(f, "tool_calls") ? "tool_use" : !strcmp(f, "length") ? "max_tokens" :
                     !strcmp(f, "content_filter") ? "refusal" : f;
    content = map_get_c(msg, "content");
    map_set_c(d, "text", content.t == T_STR ? content : str_c(""));
    map_set_c(d, "stop_reason", str_c(sr));
    map_set_c(d, "stopReason", str_c(sr));
    map_set_c(d, "model", map_get_c(j, "model"));
    map_set_c(d, "id", map_get_c(j, "id"));
    if (usage.t == T_MAP) {
        map_set_c(nu, "input_tokens", map_get_c(usage, "prompt_tokens"));
        map_set_c(nu, "output_tokens", map_get_c(usage, "completion_tokens"));
    }
    map_set_c(d, "usage", nu);
    tc = map_get_c(msg, "tool_calls");
    if (tc.t == T_LIST) {
        int64_t i;
        for (i = 0; i < AS_LIST(tc)->len; i++) {
            Value c = AS_LIST(tc)->items[i], fn = map_get_c(c, "function"), u = map_new(), args = map_get_c(fn, "arguments"), in;
            map_set_c(u, "type", str_c("tool_use"));
            map_set_c(u, "id", map_get_c(c, "id"));
            map_set_c(u, "name", map_get_c(fn, "name"));
            in = args.t == T_STR ? json_parse(T, AS_STR(args)->data, (size_t)AS_STR(args)->len) : args;
            if (T->sig) { T->sig = SIG_NONE; in = v_none(); map_set_c(u, "invalid_arguments", args); }
            map_set_c(u, "input", in);
            list_push(calls, u);
        }
    }
    map_set_c(d, "toolCalls", calls);
    map_set_c(d, "content", content);
    map_set_c(d, "raw", j);
    map_set_c(d, "refused", v_bool(!strcmp(sr, "refusal")));
    map_set_c(d, "provider", str_c(""));
    {
        Value r = native_new(&AIRESP_T, NULL);
        AS_NATIVE(r)->data = d;
        return r;
    }
}

static Value oa_body(Ctx *T, Args *a, ProvSel *ps, Value msgs) {
    Value body = map_new(), v, out = list_new(AS_LIST(msgs)->len + 1);
    int64_t i, mt = arg_int(T, a, 99, "max_tokens", arg_int(T, a, 99, "maxTokens", 8000));
    v = kwarg(a, "system");
    if (v.t == T_STR) { Value sm = map_new(); map_set_c(sm, "role", str_c("system")); map_set_c(sm, "content", v); list_push(out, sm); }
    for (i = 0; i < AS_LIST(msgs)->len; i++) list_push(out, AS_LIST(msgs)->items[i]);
    map_set_c(body, "model", str_c(ps->model));
    map_set_c(body, "messages", out);
    map_set_c(body, !strcmp(ps->p->name, "openai") ? "max_completion_tokens" : "max_tokens", v_int(mt));
    v = kwarg(a, "temperature");
    if (IS_NUM(v)) map_set_c(body, "temperature", v);
    return body;
}

static Value oa_simple(Ctx *T, Args *a, ProvSel *ps, Value msgs, Value schema) {
    Value body, j;
    if (schema.t == T_MAP) {
        SB sb;
        Value sm = map_new(), m2 = list_new(AS_LIST(msgs)->len + 1);
        int64_t i;
        sb_init(&sb);
        sb_puts(&sb, "Respond with only a JSON value (no prose, no code fences) that matches this JSON schema:\n");
        json_write(T, schema, &sb, -1, 0, 0);
        map_set_c(sm, "role", str_c("system"));
        map_set_c(sm, "content", str_from_sb(&sb));
        list_push(m2, sm);
        for (i = 0; i < AS_LIST(msgs)->len; i++) list_push(m2, AS_LIST(msgs)->items[i]);
        msgs = m2;
    }
    body = oa_body(T, a, ps, msgs);
    CHECK(T);
    if (schema.t == T_MAP && strcmp(ps->p->name, "openrouter")) {
        Value rf = map_new();
        map_set_c(rf, "type", str_c("json_object"));
        map_set_c(body, "response_format", rf);
    }
    j = oa_post(T, ps, body);
    CHECK(T);
    return oa_make_resp(T, j);
}

/* pull a JSON value out of model text (tolerates ```json fences and surrounding prose) */
static Value json_from_text(Ctx *T, Value text) {
    const char *s = AS_STR(text)->data, *a, *b, *ob = strchr(s, '{'), *ab = strchr(s, '[');
    Value r = json_parse(T, s, (size_t)AS_STR(text)->len);
    if (!T->sig) return r;
    T->sig = SIG_NONE;
    a = (ob && (!ab || ob < ab)) ? ob : ab;
    b = a ? strrchr(s, *a == '{' ? '}' : ']') : NULL;
    if (a && b && b > a) {
        r = json_parse(T, a, (size_t)(b - a + 1));
        if (!T->sig) return r;
        T->sig = SIG_NONE;
    }
    return rt_error_kind(T, "value", "ai.json: the model did not return valid JSON: %.200s", s);
}

static Value build_tools(Ctx *T, Value tools, Value fns);
static Value call_tool(Ctx *T, Value fn, Value input, int *is_error);
static Value run_tool_batch(Ctx *T, Value fns, Value names, Value inputs, Value pre_err, int parallel);

static Value oa_agent(Ctx *T, Args *a, ProvSel *ps) {
    Value prompt = argn(a, 0, "prompt"), toolsv = kwarg(a, "tools"), fns = map_new(), tools, oatools, msgs, last = v_none(), steps = list_new(4);
    Value on_step = kwarg(a, "onStep");
    int parallel = kwarg(a, "parallel").aux == 1 || truthy(kwarg(a, "parallel"));
    int64_t max_turns = arg_int(T, a, 99, "max_turns", arg_int(T, a, 99, "maxTurns", 20)), turn, i;
    if (toolsv.t != T_LIST) toolsv = list_new(0);
    tools = build_tools(T, toolsv, fns);
    CHECK(T);
    oatools = list_new(AS_LIST(tools)->len);
    for (i = 0; i < AS_LIST(tools)->len; i++) {
        Value t = AS_LIST(tools)->items[i], w = map_new(), f = map_new();
        map_set_c(f, "name", map_get_c(t, "name"));
        map_set_c(f, "description", map_get_c(t, "description"));
        map_set_c(f, "parameters", map_get_c(t, "input_schema"));
        map_set_c(w, "type", str_c("function"));
        map_set_c(w, "function", f);
        list_push(oatools, w);
    }
    msgs = list_new(4);
    if (prompt.t == T_LIST) { for (i = 0; i < AS_LIST(prompt)->len; i++) list_push(msgs, AS_LIST(prompt)->items[i]); }
    else list_push(msgs, user_msg(to_str(T, prompt)));
    for (turn = 0; turn < max_turns; turn++) {
        Value body = oa_body(T, a, ps, msgs), j, msg, tc;
        CHECK(T);
        if (AS_LIST(oatools)->len) map_set_c(body, "tools", oatools);
        j = oa_post(T, ps, body);
        CHECK(T);
        last = j;
        msg = oa_message(j);
        /* echo the assistant message back unchanged (providers with reasoning need their fields kept) */
        list_push(msgs, msg);
        tc = map_get_c(msg, "tool_calls");
        if (tc.t != T_LIST || AS_LIST(tc)->len == 0) break;
        {
            Value names = list_new(4), inputs = list_new(4), pre = list_new(4), outs;
            for (i = 0; i < AS_LIST(tc)->len; i++) {
                Value c = AS_LIST(tc)->items[i], f = map_get_c(c, "function"), args = map_get_c(f, "arguments"), input;
                input = args.t == T_STR ? json_parse(T, AS_STR(args)->data, (size_t)AS_STR(args)->len) : args;
                if (T->sig) { T->sig = SIG_NONE; input = v_none(); list_push(pre, str_c("error: tool arguments were not valid JSON")); }
                else list_push(pre, v_none());
                list_push(names, map_get_c(f, "name"));
                list_push(inputs, input);
            }
            outs = run_tool_batch(T, fns, names, inputs, pre, parallel);
            CHECK(T);
            for (i = 0; i < AS_LIST(tc)->len; i++) {
                Value c = AS_LIST(tc)->items[i], o = AS_LIST(outs)->items[i], res = AS_LIST(o)->items[0], tr, step;
                int is_err = (int)AS_LIST(o)->items[1].u.i;
                tr = map_new();
                map_set_c(tr, "role", str_c("tool"));
                map_set_c(tr, "tool_call_id", map_get_c(c, "id"));
                map_set_c(tr, "content", res);
                list_push(msgs, tr);
                step = map_new();
                map_set_c(step, "tool", AS_LIST(names)->items[i]);
                map_set_c(step, "input", AS_LIST(inputs)->items[i]);
                map_set_c(step, "output", res);
                map_set_c(step, "error", v_bool(is_err));
                list_push(steps, step);
                if (on_step.t == T_FUNC || on_step.t == T_BUILTIN) { call1(T, on_step, step); CHECK(T); }
            }
        }
    }
    if (last.t == T_NONE) return NONEV;
    {
        Value r = oa_make_resp(T, last);
        map_set_c(AS_NATIVE(r)->data, "messages", msgs);
        map_set_c(AS_NATIVE(r)->data, "steps", steps);
        map_set_c(AS_NATIVE(r)->data, "turns", v_int(turn + 1));
        return r;
    }
}

/* run fn with the selected provider; returns 1 when handled by an OpenAI-compatible provider */
static int with_provider(Ctx *T, Args *a, ProvSel *ps) {
    if (resolve_provider(T, a, ps) < 0) return -1;
    if (!strcmp(ps->p->name, "anthropic")) {
        g_key_override = ps->key && kwarg(a, "api_key").t == T_STR ? ps->key : (cfg_get("api_key").t == T_STR ? ps->key : NULL);
        g_base_override = ps->base;
        g_model_override = ps->model;
        return 0;
    }
    return 1;
}
static void provider_done(ProvSel *ps) { g_key_override = g_base_override = g_model_override = NULL; provsel_free(ps); }
static Value tag_provider(Value r, ProvSel *ps) {
    if (r.t == T_NATIVE) map_set_c(AS_NATIVE(r)->data, "provider", str_c(ps->p->name));
    return r;
}

FN(ai_configure) {
    int i;
    (void)self;
    if (ai_cfg.t != T_MAP) { ai_cfg = map_new(); gc_add_root(&ai_cfg, sizeof ai_cfg); }
    for (i = 0; i < a->nkw; i++) map_set(T, ai_cfg, a->kwn[i]->str, a->kwv[i]);
    {
        Value out = map_new(), k, v;
        int64_t pos = 0;
        while (map_iter(ai_cfg, &pos, &k, &v)) if (!str_eq_c(k, "api_key")) map_set(T, out, k, v);
        return out;
    }
}
FN(ai_providers) {
    Value l = list_new(8);
    int i;
    (void)T; (void)self; (void)a;
    for (i = 0; PROVS[i].name; i++) {
        Value m = map_new();
        map_set_c(m, "name", str_c(PROVS[i].name));
        map_set_c(m, "base_url", PROVS[i].base ? str_c(PROVS[i].base) : v_none());
        map_set_c(m, "env", str_c(PROVS[i].env1));
        map_set_c(m, "default_model", PROVS[i].model ? str_c(PROVS[i].model) : v_none());
        list_push(l, m);
    }
    return l;
}

FN(ai_complete) {
    Value prompt = argn(a, 0, "prompt"), msgs, body, j, r;
    ProvSel ps;
    int h;
    (void)self;
    msgs = list_new(1);
    list_push(msgs, user_msg(to_str(T, prompt)));
    h = with_provider(T, a, &ps);
    if (h < 0) return NONEV;
    if (h == 1) { r = oa_simple(T, a, &ps, msgs, kwarg(a, "schema")); r = T->sig ? NONEV : tag_provider(r, &ps); provider_done(&ps); return r; }
    body = ai_base_body(T, a, msgs);
    if (T->sig) { provider_done(&ps); return NONEV; }
    j = ai_post(T, body, map_get_c(body, "fallbacks").t != T_NONE);
    if (T->sig) { provider_done(&ps); return NONEV; }
    r = tag_provider(ai_finish(T, j), &ps);
    provider_done(&ps);
    return r;
}
FN(ai_chat) {
    Value msgs = argn(a, 0, "messages"), body, j, r;
    ProvSel ps;
    int h;
    (void)self;
    if (msgs.t != T_LIST) return rt_error_kind(T, "type", "ai.chat expects a list of {role, content} maps");
    h = with_provider(T, a, &ps);
    if (h < 0) return NONEV;
    if (h == 1) { r = oa_simple(T, a, &ps, msgs, v_none()); r = T->sig ? NONEV : tag_provider(r, &ps); provider_done(&ps); return r; }
    body = ai_base_body(T, a, msgs);
    if (T->sig) { provider_done(&ps); return NONEV; }
    j = ai_post(T, body, map_get_c(body, "fallbacks").t != T_NONE);
    if (T->sig) { provider_done(&ps); return NONEV; }
    r = tag_provider(ai_finish(T, j), &ps);
    provider_done(&ps);
    return r;
}
FN(ai_json) {
    /* ai.json(prompt, schema: {...}) -> parsed value (structured output) */
    Value r = ai_complete(T, self, a), text;
    CHECK(T);
    text = map_get_c(AS_NATIVE(r)->data, "text");
    return json_from_text(T, text);
}

/* JSON schema type for a parameter annotation */
static Value schema_for_type(TypeAnn *ty) {
    Value s = map_new();
    const char *n;
    if (!ty) { return s; }
    if (ty->array) {
        TypeAnn inner = *ty;
        inner.array = 0;
        map_set_c(s, "type", str_c("array"));
        map_set_c(s, "items", schema_for_type(&inner));
        return s;
    }
    n = ty->name ? ty->name->name : "any";
    if (!strcmp(n, "int") || !strncmp(n, "i", 1) || !strncmp(n, "u", 1)) {
        if (!strcmp(n, "int") || isdigit((unsigned char)n[1])) { map_set_c(s, "type", str_c("integer")); return s; }
    }
    if (!strcmp(n, "float") || !strcmp(n, "f64") || !strcmp(n, "f32") || !strcmp(n, "num")) map_set_c(s, "type", str_c("number"));
    else if (!strcmp(n, "str") || !strcmp(n, "string")) map_set_c(s, "type", str_c("string"));
    else if (!strcmp(n, "bool")) map_set_c(s, "type", str_c("boolean"));
    else if (!strcmp(n, "list") || !strcmp(n, "array")) map_set_c(s, "type", str_c("array"));
    else if (!strcmp(n, "map")) map_set_c(s, "type", str_c("object"));
    return s;
}

/* tools: list of functions or maps {name, description, fn, params?} */
typedef struct ToolDef { Value name, fn; } ToolDef;
static Value build_tools(Ctx *T, Value tools, Value fns) {
    Value out = list_new(4);
    int64_t i;
    for (i = 0; i < AS_LIST(tools)->len; i++) {
        Value t = AS_LIST(tools)->items[i], def = map_new(), fn = v_none(), name = v_none(), desc = v_none(), schema = v_none();
        if (t.t == T_MAP) {
            fn = map_get_c(t, "fn");
            name = map_get_c(t, "name");
            desc = map_get_c(t, "description");
            schema = map_get_c(t, "params");
            if (schema.t == T_NONE) schema = map_get_c(t, "input_schema");
        } else fn = t;
        if (fn.t == T_BOUND) fn = AS_BOUND(fn)->fn;
        if (fn.t != T_FUNC) return rt_error_kind(T, "type", "ai.agent tools must be functions or {name, description, fn} maps");
        if (name.t == T_NONE) name = AS_FUNC(fn)->name ? AS_FUNC(fn)->name->str : str_fmt("tool_%lld", (long long)i);
        if (desc.t == T_NONE) desc = str_fmt("Call the %s function.", AS_STR(name)->data);
        if (schema.t == T_NONE) {
            Node *d = AS_FUNC(fn)->decl;
            Value props = map_new(), req = list_new(4);
            int k;
            schema = map_new();
            for (k = 0; k < d->l1.n; k++) {
                Node *p = d->l1.items[k];
                if (p->name == S_self) continue;
                map_set(T, props, p->name->str, schema_for_type(p->type));
                if (!p->a && !(p->type && p->type->nullable)) list_push(req, p->name->str);
            }
            map_set_c(schema, "type", str_c("object"));
            map_set_c(schema, "properties", props);
            map_set_c(schema, "required", req);
        }
        map_set_c(def, "name", name);
        map_set_c(def, "description", desc);
        map_set_c(def, "input_schema", schema);
        list_push(out, def);
        map_set(T, fns, name, fn);
    }
    return out;
}

static Value call_tool(Ctx *T, Value fn, Value input, int *is_error) {
    Func *f = AS_FUNC(fn);
    Node *d = f->decl;
    Args a;
    Value *kwv;
    Sym **kwn;
    int k, n = 0;
    Value r;
    *is_error = 0;
    memset(&a, 0, sizeof a);
    kwv = (Value *)gc_alloc(sizeof(Value) * (size_t)(d->l1.n + 1), GC_SCAN);
    kwn = (Sym **)gc_alloc(sizeof(Sym *) * (size_t)(d->l1.n + 1), GC_SCAN);
    for (k = 0; k < d->l1.n; k++) {
        Node *p = d->l1.items[k];
        Value v;
        if (p->name == S_self) continue;
        if (input.t == T_MAP && map_get(NULL, input, p->name->str, &v)) { kwn[n] = p->name; kwv[n] = v; n++; }
    }
    a.nkw = n; a.kwn = kwn; a.kwv = kwv;
    r = call_value(T, fn, &a);
    if (T->sig == SIG_ERROR || T->sig == SIG_PANIC) {
        SB sb;
        sb_init(&sb);
        sb_puts(&sb, "error: ");
        sb_puts(&sb, cstr(T->errmsg));
        T->sig = SIG_NONE;
        *is_error = 1;
        return str_from_sb(&sb);
    }
    if (T->sig) return NONEV;
    if (r.t == T_ERR) { *is_error = 1; return to_str(T, AS_BOX(r)->v); }
    if (r.t == T_OK) r = AS_BOX(r)->v;
    if (r.t == T_STR) return r;
    {
        SB sb;
        sb_init(&sb);
        json_write(T, r, &sb, -1, 0, 0);
        if (T->sig) { T->sig = SIG_NONE; sb_free(&sb); return to_str(T, r); }
        return str_from_sb(&sb);
    }
}


/* ── tool execution: one thread per call when the model asks for several at once ── */
typedef struct ToolJob { Interp *I; Value fn; Value input; Value result; int is_err; int done; const char *file; } ToolJob;

static void tooljob_run2(ToolJob *j, void *base) {
    WThread *th = thread_register(base);
    Ctx *T2;
    gil_acquire(th);
    T2 = ctx_new(j->I, th);
    T2->file = j->file;
    j->result = call_tool(T2, j->fn, j->input, &j->is_err);
    if (T2->sig) {   /* exit() or a limit inside a tool: report it to the model */
        j->result = T2->sig == SIG_EXIT ? str_c("error: the tool called exit()") : str_fmt("error: %s", cstr(T2->errmsg));
        j->is_err = 1;
    }
    j->done = 1;
    gil_release(th);
    thread_unregister(th);
}
static void tooljob_run(void *arg) {
    volatile char base = 0;
    tooljob_run2((ToolJob *)arg, (void *)&base);
}

/* returns a list of [result, is_err] pairs in call order; pre_err entries that are strings are errors decided earlier */
static Value run_tool_batch(Ctx *T, Value fns, Value names, Value inputs, Value pre_err, int parallel) {
    int64_t n = AS_LIST(names)->len, i, live = 0;
    Value out = list_new(n), *fnv;
    ToolJob **jobs;
    fnv = (Value *)gc_alloc(sizeof(Value) * (size_t)(n + 1), GC_SCAN);
    jobs = (ToolJob **)gc_alloc(sizeof(ToolJob *) * (size_t)(n + 1), GC_SCAN);
    for (i = 0; i < n; i++) {
        Value pr = AS_LIST(pre_err)->items[i];
        fnv[i] = v_none();
        if (pr.t == T_STR) continue;
        if (!map_get(NULL, fns, AS_LIST(names)->items[i], &fnv[i])) fnv[i] = v_none();
        else live++;
    }
    for (i = 0; i < n; i++) {
        Value pair = list_new(2);
        list_push(pair, v_none());
        list_push(pair, v_int(0));
        list_push(out, pair);
    }
    if (!parallel || live < 2) {
        for (i = 0; i < n; i++) {
            Value pr = AS_LIST(pre_err)->items[i], res;
            int is_err = 0;
            if (pr.t == T_STR) { res = pr; is_err = 1; }
            else if (fnv[i].t == T_NONE) { res = str_fmt("error: unknown tool %s", cstr(AS_LIST(names)->items[i])); is_err = 1; }
            else { res = call_tool(T, fnv[i], AS_LIST(inputs)->items[i], &is_err); CHECK(T); }
            AS_LIST(AS_LIST(out)->items[i])->items[0] = res;
            AS_LIST(AS_LIST(out)->items[i])->items[1] = v_int(is_err);
        }
        return out;
    }
    for (i = 0; i < n; i++) {
        Value pr = AS_LIST(pre_err)->items[i];
        jobs[i] = NULL;
        if (pr.t == T_STR) { AS_LIST(AS_LIST(out)->items[i])->items[0] = pr; AS_LIST(AS_LIST(out)->items[i])->items[1] = v_int(1); continue; }
        if (fnv[i].t == T_NONE) {
            AS_LIST(AS_LIST(out)->items[i])->items[0] = str_fmt("error: unknown tool %s", cstr(AS_LIST(names)->items[i]));
            AS_LIST(AS_LIST(out)->items[i])->items[1] = v_int(1);
            continue;
        }
        jobs[i] = (ToolJob *)gc_alloc(sizeof(ToolJob), GC_SCAN);
        jobs[i]->I = T->I;
        jobs[i]->fn = fnv[i];
        jobs[i]->input = AS_LIST(inputs)->items[i];
        jobs[i]->file = T->file;
        gc_pin(jobs[i]);
        if (plat_thread_start(tooljob_run, jobs[i], 16u << 20) != 0) {
            /* could not start a thread: run it here */
            int is_err = 0;
            gc_unpin(jobs[i]);
            jobs[i]->result = call_tool(T, fnv[i], jobs[i]->input, &is_err);
            CHECK(T);
            jobs[i]->is_err = is_err;
            jobs[i]->done = 2;
        }
    }
    for (;;) {
        int all = 1;
        for (i = 0; i < n; i++) if (jobs[i] && !jobs[i]->done) { all = 0; break; }
        if (all) break;
        BLOCKING_BEGIN(T);
        plat_sleep(0.001);
        BLOCKING_END(T);
        interp_tick(T);
        if (T->sig) return NONEV;   /* time limit: the jobs stay pinned and finish on their own */
    }
    for (i = 0; i < n; i++) {
        if (!jobs[i]) continue;
        AS_LIST(AS_LIST(out)->items[i])->items[0] = jobs[i]->result;
        AS_LIST(AS_LIST(out)->items[i])->items[1] = v_int(jobs[i]->is_err);
        if (jobs[i]->done == 1) gc_unpin(jobs[i]);
    }
    return out;
}

static Value claude_agent(Ctx *T, Args *a);
FN(ai_agent) {
    ProvSel ps;
    int h = with_provider(T, a, &ps);
    Value r;
    (void)self;
    if (h < 0) return NONEV;
    r = h == 1 ? oa_agent(T, a, &ps) : claude_agent(T, a);
    if (!T->sig) r = tag_provider(r, &ps);
    provider_done(&ps);
    return T->sig ? NONEV : r;
}
static Value claude_agent(Ctx *T, Args *a) {
    Value prompt = argn(a, 0, "prompt"), toolsv = kwarg(a, "tools"), fns = map_new(), tools, msgs, body, last = v_none(), steps = list_new(4);
    int64_t max_turns = arg_int(T, a, 99, "max_turns", arg_int(T, a, 99, "maxTurns", 20)), turn;
    Value on_step = kwarg(a, "onStep");
    int parallel = kwarg(a, "parallel").aux == 1 || truthy(kwarg(a, "parallel"));
    CHECK(T);
    if (toolsv.t != T_LIST) toolsv = list_new(0);
    tools = build_tools(T, toolsv, fns);
    CHECK(T);
    msgs = list_new(4);
    if (prompt.t == T_LIST) { int64_t i; for (i = 0; i < AS_LIST(prompt)->len; i++) list_push(msgs, AS_LIST(prompt)->items[i]); }
    else list_push(msgs, user_msg(to_str(T, prompt)));
    for (turn = 0; turn < max_turns; turn++) {
        Value j, content, results, am, sr;
        int64_t i;
        int any = 0;
        body = ai_base_body(T, a, msgs);
        CHECK(T);
        if (AS_LIST(tools)->len) map_set_c(body, "tools", tools);
        j = ai_post(T, body, map_get_c(body, "fallbacks").t != T_NONE);
        CHECK(T);
        last = j;
        content = map_get_c(j, "content");
        sr = map_get_c(j, "stop_reason");
        am = map_new();
        map_set_c(am, "role", str_c("assistant"));
        map_set_c(am, "content", content);
        list_push(msgs, am);
        if (!str_eq_c(sr, "tool_use")) break;
        results = list_new(2);
        {
            Value names = list_new(4), inputs = list_new(4), pre = list_new(4), blks = list_new(4), outs;
            for (i = 0; content.t == T_LIST && i < AS_LIST(content)->len; i++) {
                Value blk = AS_LIST(content)->items[i];
                if (!str_eq_c(map_get_c(blk, "type"), "tool_use")) continue;
                any = 1;
                list_push(blks, blk);
                list_push(names, map_get_c(blk, "name"));
                list_push(inputs, map_get_c(blk, "input"));
                list_push(pre, v_none());
            }
            outs = run_tool_batch(T, fns, names, inputs, pre, parallel);
            CHECK(T);
            for (i = 0; i < AS_LIST(blks)->len; i++) {
                Value blk = AS_LIST(blks)->items[i], o = AS_LIST(outs)->items[i], res = AS_LIST(o)->items[0], tr, step;
                int is_err = (int)AS_LIST(o)->items[1].u.i;
                tr = map_new();
                map_set_c(tr, "type", str_c("tool_result"));
                map_set_c(tr, "tool_use_id", map_get_c(blk, "id"));
                map_set_c(tr, "content", res);
                if (is_err) map_set_c(tr, "is_error", v_bool(1));
                list_push(results, tr);
                step = map_new();
                map_set_c(step, "tool", AS_LIST(names)->items[i]);
                map_set_c(step, "input", AS_LIST(inputs)->items[i]);
                map_set_c(step, "output", res);
                map_set_c(step, "error", v_bool(is_err));
                list_push(steps, step);
                if (on_step.t == T_FUNC || on_step.t == T_BUILTIN) { call1(T, on_step, step); CHECK(T); }
            }
        }
        if (!any) break;
        list_push(msgs, user_msg(results));
    }
    if (last.t == T_NONE) return NONEV;
    {
        Value r = ai_finish(T, last);
        map_set_c(AS_NATIVE(r)->data, "messages", msgs);
        map_set_c(AS_NATIVE(r)->data, "steps", steps);
        map_set_c(AS_NATIVE(r)->data, "turns", v_int(turn + 1));
        return r;
    }
}
FN(ai_available) {
    char *k = plat_getenv_dup("ANTHROPIC_API_KEY"), *t = plat_getenv_dup("ANTHROPIC_AUTH_TOKEN"), *ant = plat_which("ant");
    int ok = (k && *k) || (t && *t) || ant;
    (void)T; (void)self; (void)a;
    free(k); free(t); free(ant);
    return v_bool(ok);
}

void mod_net_install(Interp *I) {
    Module *h = module_new("http"), *s = module_new("sql"), *ai = module_new("ai");
    module_fn(h, "get", http_get); module_fn(h, "post", http_post); module_fn(h, "put", http_put);
    module_fn(h, "patch", http_patch); module_fn(h, "delete", http_delete); module_fn(h, "request", http_request_fn);
    module_fn(h, "encode", http_encode); module_fn(h, "query", http_query);
    env_define(I->builtins, h->name, v_obj(T_MODULE, h), 0);
    module_fn(s, "connect", sql_connect); module_fn(s, "open", sql_connect);
    env_define(I->builtins, s->name, v_obj(T_MODULE, s), 0);
    module_add(ai, "DEFAULT_MODEL", str_c(AI_DEFAULT_MODEL));
    module_fn(ai, "complete", ai_complete); module_fn(ai, "ask", ai_complete); module_fn(ai, "chat", ai_chat);
    module_fn(ai, "json", ai_json); module_fn(ai, "agent", ai_agent); module_fn(ai, "available", ai_available);
    module_fn(ai, "configure", ai_configure); module_fn(ai, "providers", ai_providers);
    env_define(I->builtins, ai->name, v_obj(T_MODULE, ai), 0);
}
