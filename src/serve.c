/* serve.c — built-in web server: static files plus .wk pages (scripts or <?wk ?> templates). */
#include "waka.h"
#include <ctype.h>

static int ci_cmp(const char *a, const char *b) {
    while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { a++; b++; }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static const char *STATIC_EXT[] = {
    ".html", "text/html; charset=utf-8", ".htm", "text/html; charset=utf-8", ".css", "text/css; charset=utf-8",
    ".js", "text/javascript; charset=utf-8", ".mjs", "text/javascript; charset=utf-8", ".json", "application/json",
    ".txt", "text/plain; charset=utf-8", ".md", "text/markdown; charset=utf-8", ".xml", "application/xml",
    ".csv", "text/csv; charset=utf-8", ".png", "image/png", ".jpg", "image/jpeg", ".jpeg", "image/jpeg",
    ".gif", "image/gif", ".svg", "image/svg+xml", ".ico", "image/x-icon", ".webp", "image/webp",
    ".woff", "font/woff", ".woff2", "font/woff2", ".ttf", "font/ttf", ".otf", "font/otf", ".eot", "application/vnd.ms-fontobject",
    ".pdf", "application/pdf", ".zip", "application/zip", ".wasm", "application/wasm", ".map", "application/json",
    NULL, NULL
};

typedef struct Server { char *root; Policy *pol; int quiet; plat_mutex log_lock; } Server;
typedef struct Conn { Server *srv; plat_sock s; char addr[64]; } Conn;

static const char *mime_for(const char *path) {
    const char *dot = strrchr(path_basename(path), '.');
    int i;
    if (!dot) return NULL;
    for (i = 0; STATIC_EXT[i]; i += 2) {
#ifdef _WIN32
        if (!_stricmp(dot, STATIC_EXT[i])) return STATIC_EXT[i + 1];
#else
        size_t k, n = strlen(dot);
        int eq = n == strlen(STATIC_EXT[i]);
        for (k = 0; eq && k < n; k++) if (tolower((unsigned char)dot[k]) != STATIC_EXT[i][k]) eq = 0;
        if (eq) return STATIC_EXT[i + 1];
#endif
    }
    return NULL;
}

static int hexv(int c) { return isdigit(c) ? c - '0' : isxdigit(c) ? (tolower(c) - 'a' + 10) : -1; }
static char *url_decode(const char *s, size_t n, int plus) {
    char *o = (char *)malloc(n + 1);
    size_t i, k = 0;
    for (i = 0; i < n; i++) {
        if (s[i] == '%' && i + 2 < n && hexv((unsigned char)s[i + 1]) >= 0 && hexv((unsigned char)s[i + 2]) >= 0) {
            o[k++] = (char)(hexv((unsigned char)s[i + 1]) * 16 + hexv((unsigned char)s[i + 2]));
            i += 2;
        } else if (plus && s[i] == '+') o[k++] = ' ';
        else o[k++] = s[i];
    }
    o[k] = 0;
    return o;
}
static Value parse_query(const char *q, size_t n) {
    Value m = map_new();
    size_t i = 0;
    while (i < n) {
        size_t e = i, eq;
        char *k, *v;
        while (e < n && q[e] != '&') e++;
        eq = i;
        while (eq < e && q[eq] != '=') eq++;
        k = url_decode(q + i, eq - i, 1);
        v = eq < e ? url_decode(q + eq + 1, e - eq - 1, 1) : wk_strdup("");
        if (*k) map_set(NULL, m, str_c(k), str_c(v));
        free(k); free(v);
        i = e + 1;
    }
    return m;
}

/* resolve URL path under root; NULL on traversal */
static char *safe_path(const char *root, const char *upath) {
    char *dec = url_decode(upath, strlen(upath), 0), *joined, *real;
    size_t rl = strlen(root);
    const char *rel = dec;
    while (*rel == '/' || *rel == '\\') rel++;
    if (strstr(dec, "\\")) { free(dec); return NULL; }
    joined = (char *)malloc(rl + strlen(rel) + 2);
    sprintf(joined, "%s%c%s", root, PLAT_SEP, rel);
    real = plat_realpath(joined);
    free(joined);
    free(dec);
#ifdef _WIN32
    if (_strnicmp(real, root, rl) != 0 || (real[rl] && real[rl] != '\\' && real[rl] != '/')) { free(real); return NULL; }
#else
    if (strncmp(real, root, rl) != 0 || (real[rl] && real[rl] != '/')) { free(real); return NULL; }
#endif
    return real;
}

static void send_resp(plat_sock s, int code, const char *ctype, Value headers, const char *body, size_t blen, int head_only) {
    SB h;
    const char *reason = code == 200 ? "OK" : code == 201 ? "Created" : code == 204 ? "No Content" : code == 301 ? "Moved Permanently" :
                         code == 302 ? "Found" : code == 304 ? "Not Modified" : code == 400 ? "Bad Request" : code == 401 ? "Unauthorized" :
                         code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 405 ? "Method Not Allowed" :
                         code == 413 ? "Payload Too Large" : code == 500 ? "Internal Server Error" : "Status";
    int has_ct = 0;
    sb_init(&h);
    sb_printf(&h, "HTTP/1.1 %d %s\r\nServer: WakaWaka/" WAKA_VERSION "\r\nConnection: close\r\nX-Content-Type-Options: nosniff\r\n", code, reason);
    if (headers.t == T_MAP) {
        Value k, v;
        int64_t pos = 0;
        while (map_iter(headers, &pos, &k, &v)) {
            const char *ks = cstr(k), *vs = cstr(v);
            if (strpbrk(ks, "\r\n") || strpbrk(vs, "\r\n")) continue;   /* header injection guard */
            if (!ci_cmp(ks, "content-type")) has_ct = 1;
            sb_printf(&h, "%s: %s\r\n", ks, vs);
        }
    }
    if (!has_ct && ctype) sb_printf(&h, "Content-Type: %s\r\n", ctype);
    sb_printf(&h, "Content-Length: %zu\r\n\r\n", blen);
    plat_sock_send_all(s, h.buf, h.len);
    if (!head_only && blen) plat_sock_send_all(s, body, blen);
    sb_free(&h);
}

/* ── page runtime builtins ── */
typedef struct PageState { SB *out; Value headers; int status; } PageState;
static PageState *page_of(Ctx *T) { return (PageState *)AS_NATIVE(map_get_c(T->I->user, "__page__"))->ptr; }
static const NativeType PAGE_T = { "page", NULL, NULL, NULL };
static Value pg_echo(Ctx *T, Value self, Args *a) {
    int i;
    (void)self;
    for (i = 0; i < a->argc; i++) { SB s; sb_init(&s); value_str(T, a->argv[i], &s); sink_write(T->I, 0, s.buf ? s.buf : "", s.len); sb_free(&s); }
    return NONEV;
}
static Value pg_header(Ctx *T, Value self, Args *a) {
    PageState *ps = page_of(T);
    (void)self;
    map_set(T, ps->headers, to_str(T, argn(a, 0, NULL)), to_str(T, argn(a, 1, NULL)));
    return NONEV;
}
static Value pg_status(Ctx *T, Value self, Args *a) { (void)self; page_of(T)->status = (int)arg_int(T, a, 0, NULL, 200); return NONEV; }
static Value pg_die(Ctx *T, Value self, Args *a) {
    (void)self;
    if (a->argc) pg_echo(T, v_none(), a);
    T->sig = SIG_DIE;
    return NONEV;
}
static Value pg_escape(Ctx *T, Value self, Args *a) {
    Value s = to_str(T, argn(a, 0, NULL));
    SB sb;
    int64_t i;
    (void)self;
    sb_init(&sb);
    for (i = 0; i < AS_STR(s)->len; i++) {
        char c = AS_STR(s)->data[i];
        if (c == '<') sb_puts(&sb, "&lt;"); else if (c == '>') sb_puts(&sb, "&gt;"); else if (c == '&') sb_puts(&sb, "&amp;");
        else if (c == '"') sb_puts(&sb, "&quot;"); else if (c == '\'') sb_puts(&sb, "&#39;"); else sb_putc(&sb, c);
    }
    return str_from_sb(&sb);
}
static Value pg_json(Ctx *T, Value self, Args *a) {
    SB sb;
    PageState *ps = page_of(T);
    (void)self;
    sb_init(&sb);
    json_write(T, argn(a, 0, NULL), &sb, -1, 0, 0);
    CHECK(T);
    map_set_c(ps->headers, "Content-Type", str_c("application/json"));
    sink_write(T->I, 0, sb.buf, sb.len);
    sb_free(&sb);
    return NONEV;
}

/* compile a template into a script: literal text -> echo("..."), <?= e ?> -> echo(e), <?wk code ?> -> code */
char *compile_template(const char *src, size_t n) {
    SB s;
    size_t i = 0;
    sb_init(&s);
    while (i < n) {
        const char *open = NULL;
        size_t j;
        for (j = i; j + 1 < n; j++) if (src[j] == '<' && src[j + 1] == '?' && (j + 2 < n && (src[j + 2] == '=' || (j + 4 < n && !strncmp(src + j + 2, "wk", 2))))) { open = src + j; break; }
        if (!open) j = n;
        if (j > i) {
            size_t k;
            sb_puts(&s, "echo(\"");
            for (k = i; k < j; k++) {
                char c = src[k];
                if (c == '\\') sb_puts(&s, "\\\\"); else if (c == '"') sb_puts(&s, "\\\""); else if (c == '\n') sb_puts(&s, "\\n");
                else if (c == '\r') { } else if (c == '\t') sb_puts(&s, "\\t"); else sb_putc(&s, c);
            }
            sb_puts(&s, "\");\n");
        }
        if (!open) break;
        {
            int is_expr = open[2] == '=';
            size_t st = (size_t)(open - src) + (is_expr ? 3 : 4), e = st;
            while (e + 1 < n && !(src[e] == '?' && src[e + 1] == '>')) e++;
            if (is_expr) { sb_puts(&s, "echo("); sb_put(&s, src + st, e - st); sb_puts(&s, ");\n"); }
            else { sb_put(&s, src + st, e - st); sb_putc(&s, '\n'); }
            i = e + 2 <= n ? e + 2 : n;
        }
    }
    return sb_take(&s);
}

int has_template_tags(const char *s) { return strstr(s, "<?wk") || strstr(s, "<?="); }

static void run_page(Conn *c, const char *fspath, const char *method, const char *upath, Value GET, Value POST, Value headers,
                     const char *body, size_t blen, Value cookies, int head_only) {
    size_t len;
    char *src = plat_read_file(fspath, &len), *script;
    WThread *th = thread_current();
    Interp *I;
    Ctx *T;
    Program *p;
    Diag d;
    SB out;
    PageState ps;
    Value req, server, pagev;
    if (!src) { send_resp(c->s, 500, "text/plain", v_none(), "500 read error", 14, head_only); return; }
    script = has_template_tags(src) ? compile_template(src, len) : wk_strdup(src);
    sb_init(&out);
    I = interp_new(fspath, script, c->srv->pol);
    I->web_mode = 1;
    I->out.f = NULL; I->out.buf = &out;
    I->user = map_new();
    ps.out = &out; ps.headers = map_new(); ps.status = 200;
    pagev = native_new(&PAGE_T, &ps);
    map_set_c(I->user, "__page__", pagev);
    env_define(I->globals, sym_c("echo"), mk_builtin("echo", pg_echo, v_none()), 0);
    env_define(I->globals, sym_c("println"), mk_builtin("println", pg_echo, v_none()), 0);
    env_define(I->globals, sym_c("header"), mk_builtin("header", pg_header, v_none()), 0);
    env_define(I->globals, sym_c("status"), mk_builtin("status", pg_status, v_none()), 0);
    env_define(I->globals, sym_c("die"), mk_builtin("die", pg_die, v_none()), 0);
    env_define(I->globals, sym_c("escape"), mk_builtin("escape", pg_escape, v_none()), 0);
    env_define(I->globals, sym_c("sendJSON"), mk_builtin("sendJSON", pg_json, v_none()), 0);
    req = map_new();
    map_set_c(req, "method", str_c(method));
    map_set_c(req, "path", str_c(upath));
    map_set_c(req, "GET", GET);
    map_set_c(req, "POST", POST);
    map_set_c(req, "query", GET);
    map_set_c(req, "headers", headers);
    map_set_c(req, "body", str_new(body ? body : "", blen));
    map_set_c(req, "cookies", cookies);
    map_set_c(req, "remote_addr", str_c(c->addr));
    env_define(I->globals, sym_c("request"), req, 0);
    env_define(I->globals, sym_c("$_GET"), GET, 0);
    env_define(I->globals, sym_c("_GET"), GET, 0);
    env_define(I->globals, sym_c("_POST"), POST, 0);
    env_define(I->globals, sym_c("_COOKIE"), cookies, 0);
    server = map_new();
    map_set_c(server, "REQUEST_METHOD", str_c(method));
    map_set_c(server, "REQUEST_URI", str_c(upath));
    map_set_c(server, "SERVER_SOFTWARE", str_c("WakaWaka/" WAKA_VERSION));
    map_set_c(server, "REMOTE_ADDR", str_c(c->addr));
    env_define(I->globals, sym_c("_SERVER"), server, 0);
    T = ctx_new(I, th);
    p = parse_program(script, strlen(script), fspath, 0, &d);
    if (!p) {
        SB e;
        sb_init(&e);
        sb_printf(&e, "<pre>WakaWaka syntax error in %s:%d:%d: %s</pre>", path_basename(fspath), d.line, d.col, d.message);
        send_resp(c->s, 500, "text/html; charset=utf-8", v_none(), e.buf, e.len, head_only);
        sb_free(&e);
    } else {
        interp_expand_macros(I, p);
        interp_run(T, p, NULL);
        if (T->sig == SIG_ERROR || T->sig == SIG_PANIC) {
            SB e, esc;
            size_t k;
            sb_init(&e); sb_init(&esc);
            interp_error_text(T, &e, 0);
            for (k = 0; k < e.len; k++) { char ch = e.buf[k]; if (ch == '<') sb_puts(&esc, "&lt;"); else if (ch == '&') sb_puts(&esc, "&amp;"); else sb_putc(&esc, ch); }
            sb_puts(&out, "<pre>WakaWaka error: ");
            sb_put(&out, esc.buf ? esc.buf : "", esc.len);
            sb_puts(&out, "</pre>");
            ps.status = 500;
            sb_free(&e); sb_free(&esc);
        }
        send_resp(c->s, ps.status, "text/html; charset=utf-8", ps.headers, out.buf ? out.buf : "", out.len, head_only);
    }
    sb_free(&out);
    free(src);
    free(script);
}

static void handle(Conn *c) {
    SB req;
    char buf[16384];
    long n;
    char *hend = NULL, *line_end, *sp1, *sp2, method[16], *target, *fspath;
    size_t clen = 0, hlen;
    Value headers = map_new(), GET, POST, cookies = map_new();
    int head_only;
    int code = 200;
    sb_init(&req);
    while (!hend && req.len < (1u << 20)) {
        n = plat_sock_recv(c->s, buf, sizeof buf, 30);
        if (n <= 0) { sb_free(&req); return; }
        sb_put(&req, buf, (size_t)n);
        hend = strstr(req.buf, "\r\n\r\n");
    }
    if (!hend) { send_resp(c->s, 413, "text/plain", v_none(), "413", 3, 0); sb_free(&req); return; }
    hlen = (size_t)(hend - req.buf) + 4;
    line_end = strstr(req.buf, "\r\n");
    sp1 = memchr(req.buf, ' ', (size_t)(line_end - req.buf));
    sp2 = sp1 ? memchr(sp1 + 1, ' ', (size_t)(line_end - sp1 - 1)) : NULL;
    if (!sp1 || !sp2 || sp1 - req.buf >= (long)sizeof method) { send_resp(c->s, 400, "text/plain", v_none(), "400 Bad Request", 15, 0); sb_free(&req); return; }
    memcpy(method, req.buf, (size_t)(sp1 - req.buf));
    method[sp1 - req.buf] = 0;
    target = wk_strndup(sp1 + 1, (size_t)(sp2 - sp1 - 1));
    {
        char *l = line_end + 2;
        while (l < hend) {
            char *e = strstr(l, "\r\n"), *colon = memchr(l, ':', (size_t)(e - l));
            if (colon) {
                char *v = colon + 1;
                SB k;
                char *p;
                sb_init(&k);
                for (p = l; p < colon; p++) sb_putc(&k, *p);
                while (*v == ' ') v++;
                map_set(NULL, headers, str_from_sb(&k), str_new(v, (size_t)(e - v)));
            }
            l = e + 2;
        }
    }
    {
        Value v = v_none(), k, x;
        int64_t pos = 0;
        while (map_iter(headers, &pos, &k, &x)) {
            if (!ci_cmp(cstr(k), "content-length")) clen = (size_t)atol(cstr(x));
            if (!ci_cmp(cstr(k), "cookie")) v = x;
        }
        if (v.t == T_STR) {
            const char *s = cstr(v);
            while (*s) {
                const char *e = strchr(s, ';'), *eq;
                size_t L = e ? (size_t)(e - s) : strlen(s);
                while (L && *s == ' ') { s++; L--; }
                eq = memchr(s, '=', L);
                if (eq) map_set(NULL, cookies, str_new(s, (size_t)(eq - s)), str_new(eq + 1, L - (size_t)(eq - s) - 1));
                if (!e) break;
                s = e + 1;
            }
        }
    }
    if (clen > (64u << 20)) { send_resp(c->s, 413, "text/plain", v_none(), "413 Payload Too Large", 21, 0); sb_free(&req); free(target); return; }
    while (req.len - hlen < clen) {
        n = plat_sock_recv(c->s, buf, sizeof buf, 30);
        if (n <= 0) break;
        sb_put(&req, buf, (size_t)n);
    }
    head_only = !strcmp(method, "HEAD");
    {
        char *q = strchr(target, '?');
        const char *body = req.buf + hlen;
        size_t blen = req.len - hlen < clen ? req.len - hlen : clen;
        GET = q ? parse_query(q + 1, strlen(q + 1)) : map_new();
        if (q) *q = 0;
        POST = map_new();
        if (blen) {
            Value ct = map_get_c(headers, "Content-Type");
            if (ct.t == T_NONE) ct = map_get_c(headers, "content-type");
            if (ct.t == T_STR && strstr(cstr(ct), "application/x-www-form-urlencoded")) POST = parse_query(body, blen);
            else if (ct.t == T_STR && strstr(cstr(ct), "application/json")) {
                Ctx *T = ctx_new(interp_new("<json>", NULL, NULL), thread_current());
                Value j = json_parse(T, body, blen);
                if (!T->sig && j.t == T_MAP) POST = j;
            }
        }
        fspath = safe_path(c->srv->root, target);
        if (!fspath) { code = 403; send_resp(c->s, 403, "text/plain", v_none(), "403 Forbidden", 13, head_only); goto done; }
        if (plat_isdir(fspath)) {
            static const char *idx[] = { "index.wk", "index.html", "index.htm", NULL };
            int k, found = 0;
            for (k = 0; idx[k]; k++) {
                char *cand = (char *)malloc(strlen(fspath) + strlen(idx[k]) + 2);
                sprintf(cand, "%s%c%s", fspath, PLAT_SEP, idx[k]);
                if (plat_isfile(cand)) { free(fspath); fspath = cand; found = 1; break; }
                free(cand);
            }
            if (!found) { code = 403; send_resp(c->s, 403, "text/plain", v_none(), "403 Directory listing disabled", 30, head_only); free(fspath); goto done; }
        }
        if (!plat_isfile(fspath)) { code = 404; send_resp(c->s, 404, "text/plain", v_none(), "404 Not Found", 13, head_only); free(fspath); goto done; }
        {
            size_t fl = strlen(fspath);
            if (fl > 3 && !strcmp(fspath + fl - 3, ".wk")) {
                run_page(c, fspath, method, target, GET, POST, headers, body, blen, cookies, head_only);
                code = 0;
            } else {
                const char *mime = mime_for(fspath);
                if (!mime) { code = 403; send_resp(c->s, 403, "text/plain", v_none(), "403 Forbidden", 13, head_only); }
                else {
                    size_t len;
                    char *data = plat_read_file(fspath, &len);
                    if (!data) { code = 500; send_resp(c->s, 500, "text/plain", v_none(), "500 Read Error", 14, head_only); }
                    else { send_resp(c->s, 200, mime, v_none(), data, len, head_only); free(data); }
                }
            }
        }
        free(fspath);
    }
done:
    if (!c->srv->quiet) {
        plat_mutex_lock(&c->srv->log_lock);
        if (code) printf("  %s %s -> %d\n", method, target, code);
        else printf("  %s %s -> page\n", method, target);
        fflush(stdout);
        plat_mutex_unlock(&c->srv->log_lock);
    }
    free(target);
    sb_free(&req);
}

static void conn_entry2(Conn *c, void *base) {
    WThread *th = thread_register(base);
    gil_acquire(th);
    handle(c);
    plat_sock_close(c->s);
    free(c);
    gil_release(th);
    thread_unregister(th);
}
static void conn_entry(void *arg) {
    volatile char base = 0;
    conn_entry2((Conn *)arg, (void *)&base);
}

int serve_main(const char *root, const char *host, int port, Policy *pol, int quiet) {
    Server *srv;
    plat_sock ls;
    char err[256];
    WThread *th = thread_current();
    if (!plat_isdir(root)) { fprintf(stderr, "waka serve: directory not found: %s\n", root); return 2; }
    srv = (Server *)calloc(1, sizeof *srv);
    srv->root = plat_realpath(root);
    srv->pol = pol;
    srv->quiet = quiet;
    plat_mutex_init(&srv->log_lock);
    ls = plat_tcp_listen(host, port, err, sizeof err);
    if (ls == PLAT_BADSOCK) { fprintf(stderr, "waka serve: %s\n", err); return 1; }
    printf("WakaWaka web server running at http://%s:%d/\nServing: %s\nPress Ctrl+C to stop.\n\n", host, plat_tcp_port(ls), srv->root);
    fflush(stdout);
    for (;;) {
        Conn *c = (Conn *)calloc(1, sizeof *c);
        gil_release(th);
        c->s = plat_tcp_accept(ls, c->addr, sizeof c->addr);
        gil_acquire(th);
        if (c->s == PLAT_BADSOCK) { free(c); continue; }
        c->srv = srv;
        if (plat_thread_start(conn_entry, c, 8u << 20) != 0) { plat_sock_close(c->s); free(c); }
    }
}
