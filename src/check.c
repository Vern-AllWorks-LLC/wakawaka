/* check.c — gradual type checker and linter for `waka check`.
 *
 * A single pass over the AST with lexical scopes that mirror the
 * interpreter's runtime rules (block scopes, implicit definition by plain
 * assignment, only top-level `fn` declarations are hoisted, `let`/`const`
 * are immutable, `break` cannot cross a function boundary, a `pyblock` may
 * define any name).  Types are inferred where they are certain (literals,
 * annotations, immutable bindings, known builtins and user functions with
 * declared return types); everything else is `any`, so the checker stays
 * quiet unless it is sure.
 *
 * Diagnostic codes:
 *   errors   undefined-name, use-before-def, immutable-assign, arg-count,
 *            unknown-kwarg, break-outside-loop, undefined-label, receive-outside-actor
 *   warnings type-mismatch, return-type, unused-variable, unreachable,
 *            unknown-field, duplicate-key, division-by-zero
 */
#include "waka.h"
#include <ctype.h>

/* ═══════════════════════════ types ════════════════════════════════════ */
enum { TY_ANY = 0, TY_INT, TY_FLOAT, TY_STR, TY_BOOL, TY_NONE, TY_LIST, TY_MAP, TY_TUPLE, TY_TENSOR,
       TY_FN, TY_RANGE, TY_OPT, TY_RES, TY_CLASS, TY_MODULE, TY_CHAN };
typedef struct Ty { int k; int nullable; Sym *cls; } Ty;

static Ty ty(int k) { Ty t; t.k = k; t.nullable = 0; t.cls = NULL; return t; }
static Ty ty_cls(Sym *s) { Ty t = ty(TY_CLASS); t.cls = s; return t; }
static const char *ty_name(Ty t, char *buf, size_t n) {
    static const char *names[] = { "any", "int", "float", "str", "bool", "none", "list", "map", "tuple", "tensor",
                                   "fn", "range", "Option", "Result", "class", "module", "chan" };
    const char *b = t.k == TY_CLASS && t.cls ? t.cls->name : names[t.k];
    snprintf(buf, n, "%s%s", t.nullable ? "?" : "", b);
    return buf;
}
static int is_prim(int k) { return k == TY_INT || k == TY_FLOAT || k == TY_STR || k == TY_BOOL || k == TY_NONE || k == TY_LIST || k == TY_MAP || k == TY_FN || k == TY_TUPLE || k == TY_RANGE; }
static int is_num(int k) { return k == TY_INT || k == TY_FLOAT || k == TY_BOOL; }

/* ═══════════════════════════ scopes ═══════════════════════════════════ */
enum { BK_BUILTIN, BK_LET, BK_VAR, BK_CONST, BK_FN, BK_CLASS, BK_VARIANT, BK_PARAM, BK_LOOP, BK_PAT,
       BK_IMPORT, BK_MODULE, BK_MACRO };
enum { SC_BUILTIN, SC_TOP, SC_FN, SC_BLOCK, SC_MODULE, SC_CLASS };

typedef struct Bind {
    Sym *name;
    int kind, defined, used, implicit, ambiguous, reported;
    int line, col;
    Ty ty;
    Node *decl;
} Bind;

typedef struct Scope {
    struct Scope *parent;
    Bind *b; int n, cap;
    int kind, fdepth, pyblock, warn_unused;
} Scope;

typedef struct ClassInfo { Sym *name; Node *decl; } ClassInfo;

typedef struct Ck {
    Program *p;
    const char *file;
    Diag *d; int nd, cap, nerr;
    Scope *sc;
    int fdepth;
    /* function context */
    int in_fn, has_ret, in_actor;
    Ty ret;
    Sym **tparams; int ntparams, captp;
    /* loop context */
    Sym **labels; int nlabels, caplab;
    int loops;
    /* names */
    Sym **macro_refs; int nmref, capmref;
    Sym **assigned; int nassigned, capassigned;
    ClassInfo *cls; int ncls, capcls;
} Ck;

static void sympush(Sym ***arr, int *n, int *cap, Sym *s) {
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 16; *arr = (Sym **)realloc(*arr, sizeof(Sym *) * (size_t)*cap); }
    (*arr)[(*n)++] = s;
}
static int symin(Sym **arr, int n, Sym *s) {
    int i;
    for (i = 0; i < n; i++) if (arr[i] == s) return 1;
    return 0;
}

/* ── diagnostics ── */
static void diag(Ck *c, const char *sev, const char *code, Node *at, const char *hint, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    Diag *d;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (c->nd == c->cap) { c->cap = c->cap ? c->cap * 2 : 16; c->d = (Diag *)realloc(c->d, sizeof(Diag) * (size_t)c->cap); }
    d = &c->d[c->nd++];
    memset(d, 0, sizeof *d);
    d->severity = sev;
    d->code = code;
    d->message = wk_strdup(buf);
    d->hint = hint ? wk_strdup(hint) : NULL;
    d->file = c->file;
    d->line = at ? at->line : 0;
    d->col = at ? at->col : 0;
    if (!strcmp(sev, "error")) c->nerr++;
}

static Scope *scope_push(Ck *c, int kind) {
    Scope *s = (Scope *)calloc(1, sizeof(Scope));
    s->parent = c->sc;
    s->kind = kind;
    s->fdepth = c->fdepth;
    /* only function-local bindings are reported as unused (program and module
       level names may be used by importers) */
    s->warn_unused = kind == SC_FN || (kind == SC_BLOCK && c->in_fn);
    c->sc = s;
    return s;
}
static Bind *bind_find_local(Scope *s, Sym *name) {
    int i;
    for (i = s->n - 1; i >= 0; i--) if (s->b[i].name == name) return &s->b[i];
    return NULL;
}
static Bind *bind_add(Scope *s, Sym *name, int kind, Node *at) {
    Bind *b;
    if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 8; s->b = (Bind *)realloc(s->b, sizeof(Bind) * (size_t)s->cap); }
    b = &s->b[s->n++];
    memset(b, 0, sizeof *b);
    b->name = name;
    b->kind = kind;
    b->line = at ? at->line : 0;
    b->col = at ? at->col : 0;
    return b;
}
static int pyblock_in_chain(Scope *s) {
    for (; s; s = s->parent) if (s->pyblock) return 1;
    return 0;
}
static void report_unused(Ck *c, Scope *s) {
    int i;
    if (!s->warn_unused || pyblock_in_chain(s)) return;
    for (i = 0; i < s->n; i++) {
        Bind *b = &s->b[i];
        Node at;
        if (b->used || b->implicit || !b->defined) continue;
        if (!(b->kind == BK_LET || b->kind == BK_VAR || b->kind == BK_CONST)) continue;
        if (b->name->name[0] == '_') continue;
        if (symin(c->macro_refs, c->nmref, b->name)) continue;
        memset(&at, 0, sizeof at);
        at.line = b->line;
        at.col = b->col;
        diag(c, "warning", "unused-variable", &at, "remove it, or prefix the name with '_' if it is intentionally unused",
             "variable '%s' is never used", b->name->name);
    }
}
static void scope_pop(Ck *c) {
    Scope *s = c->sc;
    report_unused(c, s);
    c->sc = s->parent;
    free(s->b);
    free(s);
}

/* ═══════════════════════════ builtins ═════════════════════════════════ */
static const char *BUILTIN_FNS[] = {
    "println", "print", "eprintln", "eprint", "readln", "input", "readlines", "readAll", "int", "float", "str",
    "bool", "list", "tuple", "dict", "bytes", "chr", "ord", "isInt", "isFloat", "isNum", "isStr", "isBool",
    "isList", "isMap", "isNone", "isSome", "isOk", "isErr", "isFn", "typeof", "type", "len", "range", "zip",
    "enumerate", "map", "filter", "reduce", "sorted", "reversed", "any", "all", "sum", "min", "max", "abs",
    "round", "pow", "divmod", "exit", "panic", "assert", "assertEq", "copy", "id", "hash", "repr", "sleep",
    "format", "chan", "recv", "send", "some", "ok", "err",
    /* web pages (waka serve) */
    "echo", "header", "status", "die", "escape", "sendJSON",
    NULL
};
static const char *BUILTIN_MODULES[] = {
    "shell", "math", "stats", "rand", "time", "os", "file", "fs", "json", "csv", "yaml", "regex", "re", "crypto",
    "base64", "tensor", "ad", "pipeline", "model", "ml", "DataFrame", "plot", "gpu", "http", "sql", "ai", "py",
    "jvm", "node",
    /* web pages (waka serve) */
    "request", "$_GET", "_GET", "_POST", "_COOKIE", "_SERVER",
    NULL
};
static const char *KEYWORD_NAMES[] = { "self", "super", "new", NULL };

static Ty builtin_ret(const char *n) {
    static const char *ints[] = { "len", "ord", "hash", "id", NULL };
    static const char *strs[] = { "str", "repr", "chr", "readln", "input", "readAll", "format", "typeof", "type", NULL };
    static const char *bools[] = { "bool", "isInt", "isFloat", "isNum", "isStr", "isBool", "isList", "isMap", "isNone",
                                   "isSome", "isOk", "isErr", "isFn", "any", "all", NULL };
    static const char *lists[] = { "list", "sorted", "readlines", NULL };
    int i;
    for (i = 0; ints[i]; i++) if (!strcmp(n, ints[i])) return ty(TY_INT);
    for (i = 0; strs[i]; i++) if (!strcmp(n, strs[i])) return ty(TY_STR);
    for (i = 0; bools[i]; i++) if (!strcmp(n, bools[i])) return ty(TY_BOOL);
    for (i = 0; lists[i]; i++) if (!strcmp(n, lists[i])) return ty(TY_LIST);
    /* int("x") / float("x") return none when the text does not parse */
    if (!strcmp(n, "int")) { Ty t = ty(TY_INT); t.nullable = 1; return t; }
    if (!strcmp(n, "float")) { Ty t = ty(TY_FLOAT); t.nullable = 1; return t; }
    if (!strcmp(n, "dict")) return ty(TY_MAP);
    if (!strcmp(n, "tuple")) return ty(TY_TUPLE);
    if (!strcmp(n, "range")) return ty(TY_RANGE);
    if (!strcmp(n, "chan")) return ty(TY_CHAN);
    if (!strcmp(n, "some")) return ty(TY_OPT);
    if (!strcmp(n, "ok") || !strcmp(n, "err")) return ty(TY_RES);
    return ty(TY_ANY);
}

/* ═══════════════════════════ name resolution ══════════════════════════ */
static ClassInfo *class_find(Ck *c, Sym *name) {
    int i;
    for (i = c->ncls - 1; i >= 0; i--) if (c->cls[i].name == name) return &c->cls[i];
    return NULL;
}

/* resolve a name the way the runtime would at this point; *pending is set when a
   later declaration in the current function exists but has not run yet */
static Bind *lookup_raw(Ck *c, Sym *name, Bind **pending, Scope **where) {
    Scope *s;
    if (pending) *pending = NULL;
    for (s = c->sc; s; s = s->parent) {
        Bind *b = bind_find_local(s, name);
        if (!b) continue;
        if (b->defined || s->fdepth < c->fdepth || s->kind == SC_BUILTIN) { if (where) *where = s; return b; }
        if (pending && !*pending) *pending = b;
    }
    return NULL;
}

static int edit_distance(const char *a, const char *b) {
    int la = (int)strlen(a), lb = (int)strlen(b), i, j, *prev, *cur, r;
    if (la > 40 || lb > 40) return 99;
    prev = (int *)malloc(sizeof(int) * (size_t)(lb + 1));
    cur = (int *)malloc(sizeof(int) * (size_t)(lb + 1));
    for (j = 0; j <= lb; j++) prev[j] = j;
    for (i = 1; i <= la; i++) {
        cur[0] = i;
        for (j = 1; j <= lb; j++) {
            int cost = tolower((unsigned char)a[i - 1]) == tolower((unsigned char)b[j - 1]) ? 0 : 1;
            int v = prev[j] + 1;
            if (cur[j - 1] + 1 < v) v = cur[j - 1] + 1;
            if (prev[j - 1] + cost < v) v = prev[j - 1] + cost;
            cur[j] = v;
        }
        memcpy(prev, cur, sizeof(int) * (size_t)(lb + 1));
    }
    r = prev[lb];
    free(prev); free(cur);
    return r;
}
static const char *suggest(Ck *c, Sym *name) {
    Scope *s;
    const char *best = NULL;
    int bestd = 3, nl = (int)strlen(name->name), i;
    if (nl <= 2) bestd = 2;
    for (s = c->sc; s; s = s->parent) {
        for (i = 0; i < s->n; i++) {
            int d;
            if (s->b[i].name == name || !s->b[i].defined) continue;
            d = edit_distance(name->name, s->b[i].name->name);
            if (d < bestd && d < nl) { bestd = d; best = s->b[i].name->name; }
        }
    }
    return best;
}

/* read a name */
static Bind *use_name(Ck *c, Node *at, Sym *name) {
    Bind *pending, *b;
    int i;
    for (i = 0; KEYWORD_NAMES[i]; i++) if (!strcmp(name->name, KEYWORD_NAMES[i])) return NULL;
    b = lookup_raw(c, name, &pending, NULL);
    if (b) { b->used = 1; return b; }
    if (pyblock_in_chain(c->sc)) return NULL;
    if (pending && pending->implicit) {
        char hint[300];
        pending->used = 1;
        snprintf(hint, sizeof hint, "'%s' is first assigned at line %d, after this use; declare it earlier with 'var'", name->name, pending->line);
        diag(c, "error", "undefined-name", at, hint, "undefined name '%s'", name->name);
        return NULL;
    }
    if (pending) {
        char hint[300];
        pending->used = 1;
        snprintf(hint, sizeof hint, "'%s' is declared at line %d; move the declaration before this use", name->name, pending->line);
        diag(c, "error", "use-before-def", at, hint, "'%s' is used before it is defined", name->name);
        return NULL;
    }
    {
        const char *sug = suggest(c, name);
        char hint[300];
        if (sug) snprintf(hint, sizeof hint, "did you mean '%s'?", sug);
        diag(c, "error", "undefined-name", at, sug ? hint : "declare it with 'let' or 'var', or import it", "undefined name '%s'", name->name);
    }
    return NULL;
}

/* ═══════════════════════════ annotations ══════════════════════════════ */
static Ty resolve_type(Ck *c, TypeAnn *t) {
    const char *n;
    Ty r;
    Bind *b;
    if (!t || !t->name) return ty(TY_ANY);
    n = t->name->name;
    if (t->array) { r = ty(TY_LIST); r.nullable = t->nullable; return r; }
    if (t->pointer || t->ref) return ty(TY_ANY);
    if (symin(c->tparams, c->ntparams, t->name)) r = ty(TY_ANY);
    else if (!strcmp(n, "int") || !strcmp(n, "i8") || !strcmp(n, "i16") || !strcmp(n, "i32") || !strcmp(n, "i64") ||
             !strcmp(n, "u8") || !strcmp(n, "u16") || !strcmp(n, "u32") || !strcmp(n, "u64") || !strcmp(n, "usize") ||
             !strcmp(n, "isize"))
        r = ty(TY_INT);
    else if (!strcmp(n, "float") || !strcmp(n, "f32") || !strcmp(n, "f64") || !strcmp(n, "double")) r = ty(TY_FLOAT);
    else if (!strcmp(n, "str") || !strcmp(n, "string") || !strcmp(n, "String")) r = ty(TY_STR);
    else if (!strcmp(n, "bool")) r = ty(TY_BOOL);
    else if (!strcmp(n, "none") || !strcmp(n, "void")) r = ty(TY_NONE);
    else if (!strcmp(n, "list") || !strcmp(n, "array") || !strcmp(n, "List") || !strcmp(n, "Array") || !strcmp(n, "Vec")) r = ty(TY_LIST);
    else if (!strcmp(n, "map") || !strcmp(n, "Map") || !strcmp(n, "dict") || !strcmp(n, "HashMap") || !strcmp(n, "Dict")) r = ty(TY_MAP);
    else if (!strcmp(n, "tensor") || !strcmp(n, "Tensor")) r = ty(TY_TENSOR);
    else if (!strcmp(n, "fn")) r = ty(TY_FN);
    else if (!strcmp(n, "tuple")) r = ty(TY_TUPLE);
    else if (!strcmp(n, "chan")) r = ty(TY_CHAN);
    else if (!strcmp(n, "Result")) r = ty(TY_RES);
    else if (!strcmp(n, "Option")) r = ty(TY_OPT);
    else if ((b = lookup_raw(c, t->name, NULL, NULL)) != NULL && b->kind == BK_CLASS && class_find(c, t->name)) r = ty_cls(t->name);
    else r = ty(TY_ANY);
    if (t->nullable) r.nullable = 1;
    return r;
}

static int class_is_interface_or_enum(Ck *c, Sym *name) {
    ClassInfo *ci = class_find(c, name);
    return !ci || ci->decl->kind == N_INTERFACE || ci->decl->kind == N_ENUM;
}
/* is class `sub` the same as or derived from `sup`? -1 unknown */
static int class_derives(Ck *c, Sym *sub, Sym *sup) {
    int guard = 0;
    while (sub && guard++ < 64) {
        ClassInfo *ci;
        if (sub == sup) return 1;
        ci = class_find(c, sub);
        if (!ci) return -1;
        if (ci->decl->l3.n) {
            int i;
            for (i = 0; i < ci->decl->l3.n; i++) if (ci->decl->l3.items[i]->name == sup) return 1;
        }
        if (!ci->decl->str) return 0;
        sub = sym_c(ci->decl->str);
    }
    return -1;
}

/* may a value of type `a` be stored where `d` is declared? */
static int compatible(Ck *c, Ty d, Ty a) {
    if (d.k == TY_ANY || a.k == TY_ANY) return 1;
    if (a.k == TY_NONE) return d.nullable || d.k == TY_NONE || d.k == TY_OPT;
    if (d.nullable && a.k == TY_OPT) return 1;
    if (d.k == TY_OPT) return 1;
    if (d.k == TY_CLASS) {
        if (class_is_interface_or_enum(c, d.cls)) return 1;
        if (a.k == TY_CLASS) return class_derives(c, a.cls, d.cls) != 0;
        return !is_prim(a.k);
    }
    if (a.k == TY_CLASS) return !is_prim(d.k) || d.k == TY_FN;
    if (d.k == a.k) return 1;
    if (d.k == TY_FLOAT && a.k == TY_INT) return 1;
    if (d.k == TY_LIST && (a.k == TY_RANGE || a.k == TY_TUPLE)) return 1;
    if (d.k == TY_TUPLE && a.k == TY_LIST) return 1;
    if (!is_prim(d.k) || !is_prim(a.k)) return d.k == TY_RES ? (a.k == TY_RES) : 1;
    return 0;
}

/* ═══════════════════════════ pre-passes ═══════════════════════════════ */
static void collect_assigned(Ck *c, Node *n) {
    int i;
    if (!n) return;
    if (n->kind == N_ASSIGN) {
        if (n->a->kind == N_IDENT) sympush(&c->assigned, &c->nassigned, &c->capassigned, n->a->name);
        else if (n->a->kind == N_TUPLE)
            for (i = 0; i < n->a->l1.n; i++)
                if (n->a->l1.items[i]->kind == N_IDENT) sympush(&c->assigned, &c->nassigned, &c->capassigned, n->a->l1.items[i]->name);
    }
    collect_assigned(c, n->a); collect_assigned(c, n->b); collect_assigned(c, n->c); collect_assigned(c, n->d);
    for (i = 0; i < n->l1.n; i++) collect_assigned(c, n->l1.items[i]);
    for (i = 0; i < n->l2.n; i++) collect_assigned(c, n->l2.items[i]);
    for (i = 0; i < n->l3.n; i++) collect_assigned(c, n->l3.items[i]);
}
static void collect_idents(Ck *c, Node *n) {
    int i;
    if (!n) return;
    if (n->kind == N_IDENT) sympush(&c->macro_refs, &c->nmref, &c->capmref, n->name);
    collect_idents(c, n->a); collect_idents(c, n->b); collect_idents(c, n->c); collect_idents(c, n->d);
    for (i = 0; i < n->l1.n; i++) collect_idents(c, n->l1.items[i]);
    for (i = 0; i < n->l2.n; i++) collect_idents(c, n->l2.items[i]);
    for (i = 0; i < n->l3.n; i++) collect_idents(c, n->l3.items[i]);
}
static void collect_classes(Ck *c, Node *n) {
    int i;
    if (!n) return;
    if (n->kind == N_CLASS || n->kind == N_STRUCT || n->kind == N_ACTOR || n->kind == N_INTERFACE || n->kind == N_ENUM) {
        if (c->ncls == c->capcls) { c->capcls = c->capcls ? c->capcls * 2 : 16; c->cls = (ClassInfo *)realloc(c->cls, sizeof(ClassInfo) * (size_t)c->capcls); }
        c->cls[c->ncls].name = n->name;
        c->cls[c->ncls].decl = n;
        c->ncls++;
    }
    if (n->kind == N_FSTR || n->kind == N_SHELL || n->kind == N_SQL) return;
    collect_classes(c, n->a); collect_classes(c, n->b); collect_classes(c, n->c); collect_classes(c, n->d);
    for (i = 0; i < n->l1.n; i++) collect_classes(c, n->l1.items[i]);
    for (i = 0; i < n->l2.n; i++) collect_classes(c, n->l2.items[i]);
}

/* declare the names a statement list introduces (before running it) */
static void predeclare(Scope *s, NodeList *l) {
    int i, j;
    for (i = 0; i < l->n; i++) {
        Node *st = l->items[i];
        Bind *b;
        switch (st->kind) {
        case N_LET: case N_CONST:
            for (j = 0; j < st->nsyms; j++) {
                if (bind_find_local(s, st->syms[j])) continue;
                b = bind_add(s, st->syms[j], st->kind == N_CONST ? BK_CONST : (st->flags & NF_MUTABLE) ? BK_VAR : BK_LET, st);
                b->decl = st;
            }
            break;
        case N_FN:
            b = bind_find_local(s, st->name);
            if (b) { if (b->kind == BK_FN) b->ambiguous = 1; break; }
            b = bind_add(s, st->name, BK_FN, st);
            b->decl = st;
            b->ty = ty(TY_FN);
            if (s->kind == SC_TOP) b->defined = 1;   /* top-level functions are hoisted */
            break;
        case N_CLASS: case N_STRUCT: case N_ACTOR: case N_INTERFACE: case N_ENUM:
            if (!bind_find_local(s, st->name)) { b = bind_add(s, st->name, BK_CLASS, st); b->decl = st; }
            if (st->kind == N_ENUM)
                for (j = 0; j < st->l1.n; j++)
                    if (!bind_find_local(s, st->l1.items[j]->name)) { b = bind_add(s, st->l1.items[j]->name, BK_VARIANT, st->l1.items[j]); b->decl = st; }
            break;
        case N_MODULE:
            if (!bind_find_local(s, st->name)) bind_add(s, st->name, BK_MODULE, st);
            break;
        case N_MACRO:
            if (!bind_find_local(s, st->name)) { b = bind_add(s, st->name, BK_MACRO, st); b->decl = st; b->defined = 1; }
            break;
        case N_PYBLOCK:
            s->pyblock = 1;
            break;
        default: break;
        }
    }
    /* names first created by a plain assignment */
    for (i = 0; i < l->n; i++) {
        Node *st = l->items[i];
        if (st->kind != N_ASSIGN || st->op != TK_EQ) continue;
        if (st->a->kind == N_IDENT) {
            if (!bind_find_local(s, st->a->name)) { Bind *b = bind_add(s, st->a->name, BK_VAR, st->a); b->implicit = 1; }
        } else if (st->a->kind == N_TUPLE) {
            for (j = 0; j < st->a->l1.n; j++) {
                Node *t = st->a->l1.items[j];
                if (t->kind == N_IDENT && !bind_find_local(s, t->name)) { Bind *b = bind_add(s, t->name, BK_VAR, t); b->implicit = 1; }
            }
        }
    }
}

/* ═══════════════════════════ walking ══════════════════════════════════ */
static Ty infer(Ck *c, Node *n);
static void check_stmt(Ck *c, Node *s);
static void check_list(Ck *c, NodeList *l);
static void check_fn(Ck *c, Node *fn, Node *owner);

static void check_block_scope(Ck *c, Node *b) {
    scope_push(c, SC_BLOCK);
    predeclare(c->sc, &b->l1);
    check_list(c, &b->l1);
    scope_pop(c);
}

/* define (or redefine) a declared name at the point its declaration runs */
static Bind *define_here(Ck *c, Sym *name, int kind, Node *at) {
    Bind *b = bind_find_local(c->sc, name);
    if (b && b->defined && !b->implicit) {
        /* redeclaration shadows the previous binding */
        Scope tmp;
        memset(&tmp, 0, sizeof tmp);
        tmp.warn_unused = c->sc->warn_unused;
        tmp.b = b; tmp.n = 1;
        if (!pyblock_in_chain(c->sc)) report_unused(c, &tmp);
        b->used = 0;
    }
    if (!b) b = bind_add(c->sc, name, kind, at);
    b->kind = kind;
    b->defined = 1;
    b->implicit = 0;
    b->line = at ? at->line : 0;
    b->col = at ? at->col : 0;
    return b;
}

static void push_loop(Ck *c, Node *loop) {
    c->loops++;
    sympush(&c->labels, &c->nlabels, &c->caplab, loop->ndecos ? loop->decos[loop->ndecos - 1] : NULL);
}
static void pop_loop(Ck *c) { c->loops--; c->nlabels--; }

static void bind_pattern(Ck *c, Node *p) {
    int i;
    if (!p) return;
    switch (p->kind) {
    case P_IDENT:
        if (p->flags & NF_PAREN) return;
        {
            Bind *b = lookup_raw(c, p->name, NULL, NULL);
            if (b && b->kind == BK_VARIANT) { b->used = 1; return; }
            b = define_here(c, p->name, BK_PAT, p);
            b->used = 1;
        }
        return;
    case P_LIT: infer(c, p->a); return;
    case P_RANGE: infer(c, p->a); infer(c, p->b); return;
    case P_OR: bind_pattern(c, p->a); bind_pattern(c, p->b); return;
    case P_SOME: case P_OK: case P_ERR: bind_pattern(c, p->a); return;
    case P_TUPLE: case P_STRUCT: case P_ENUM:
        for (i = 0; i < p->l1.n; i++) bind_pattern(c, p->l1.items[i]);
        return;
    default: return;
    }
}

static Ty check_arms(Ck *c, Node *n, int receive) {
    int i;
    Ty common = ty(TY_ANY);
    int first = 1, same = 1;
    for (i = 0; i < n->l1.n; i++) {
        Node *arm = n->l1.items[i];
        Ty t = ty(TY_ANY);
        scope_push(c, SC_BLOCK);
        c->sc->warn_unused = 0;
        bind_pattern(c, arm->a);
        if (arm->b) infer(c, arm->b);
        if (arm->c->kind == N_BLOCK) check_block_scope(c, arm->c);
        else if (!receive && (arm->c->kind == N_RETURN || arm->c->kind == N_BREAK || arm->c->kind == N_CONTINUE)) check_stmt(c, arm->c);
        else t = infer(c, arm->c);
        scope_pop(c);
        if (first) { common = t; first = 0; }
        else if (t.k != common.k || t.cls != common.cls) same = 0;
    }
    return same ? common : ty(TY_ANY);
}

/* ── calls ── */
static int param_is_self(Node *p) { return !strcmp(p->name->name, "self"); }

static void check_args_against(Ck *c, Node *call, Node *fn, int extra) {
    int i, j, npos = call->l1.n + extra, variadic = 0, nparams = 0, spread = 0;
    const char *fname = fn->name ? fn->name->name : "function";
    for (i = 0; i < call->l1.n; i++) {
        Node *a = call->l1.items[i];
        if (a->kind == N_UNARY && a->op == TK_DOTDOT) spread = 1;
    }
    for (i = 0; i < fn->l1.n; i++) {
        Node *p = fn->l1.items[i];
        if (param_is_self(p)) continue;
        if (p->flags & NF_VARIADIC) { variadic = 1; continue; }
        nparams++;
    }
    /* keyword names must exist */
    for (i = 0; i < call->l2.n; i++) {
        int ok = 0;
        for (j = 0; j < fn->l1.n; j++) if (fn->l1.items[j]->name == call->syms[i]) ok = 1;
        if (!ok) {
            char hint[400];
            SB sb;
            sb_init(&sb);
            for (j = 0; j < fn->l1.n; j++) {
                if (param_is_self(fn->l1.items[j])) continue;
                if (sb.len) sb_puts(&sb, ", ");
                sb_puts(&sb, fn->l1.items[j]->name->name);
            }
            snprintf(hint, sizeof hint, "parameters of %s(): %s", fname, sb.len ? sb.buf : "(none)");
            sb_free(&sb);
            diag(c, "error", "unknown-kwarg", call->l2.items[i], hint, "%s() got an unexpected keyword argument '%s'", fname, call->syms[i]->name);
        }
    }
    if (spread) return;
    if (!variadic && npos > nparams) {
        diag(c, "error", "arg-count", call, NULL, "%s() takes %d argument%s but %d %s given", fname, nparams,
             nparams == 1 ? "" : "s", npos, npos == 1 ? "was" : "were");
        return;
    }
    {
        int pi = 0;
        for (i = 0; i < fn->l1.n; i++) {
            Node *p = fn->l1.items[i];
            int kw = 0;
            if (param_is_self(p) || (p->flags & NF_VARIADIC)) continue;
            if (pi < npos) {
                /* positional argument type */
                int ai = pi - extra;
                if (ai >= 0 && p->type) {
                    Ty d = resolve_type(c, p->type), a = infer(c, call->l1.items[ai]);
                    if (!compatible(c, d, a)) {
                        char b1[64], b2[64];
                        diag(c, "warning", "type-mismatch", call->l1.items[ai], NULL, "argument '%s' of %s() expects %s, got %s",
                             p->name->name, fname, ty_name(d, b1, sizeof b1), ty_name(a, b2, sizeof b2));
                    }
                }
                pi++;
                continue;
            }
            pi++;
            for (j = 0; j < call->l2.n; j++) if (call->syms[j] == p->name) { kw = 1; break; }
            if (kw) {
                if (p->type) {
                    Ty d = resolve_type(c, p->type), a = infer(c, call->l2.items[j]);
                    if (!compatible(c, d, a)) {
                        char b1[64], b2[64];
                        diag(c, "warning", "type-mismatch", call->l2.items[j], NULL, "argument '%s' of %s() expects %s, got %s",
                             p->name->name, fname, ty_name(d, b1, sizeof b1), ty_name(a, b2, sizeof b2));
                    }
                }
                continue;
            }
            if (p->a || (p->type && p->type->nullable)) continue;
            diag(c, "error", "arg-count", call, NULL, "%s() missing required argument '%s'", fname, p->name->name);
            return;
        }
    }
}

static Ty fn_ret_type(Ck *c, Node *fn) {
    Ty r;
    Sym **save = c->tparams;
    int ns = c->ntparams, cap = c->captp, i;
    if (!fn->type) return ty(TY_ANY);
    if (!strcmp(fn->type->name ? fn->type->name->name : "", "Self")) return ty(TY_ANY);
    c->tparams = NULL; c->ntparams = 0; c->captp = 0;
    for (i = 0; i < ns; i++) sympush(&c->tparams, &c->ntparams, &c->captp, save[i]);
    for (i = 0; i < fn->nsyms; i++) sympush(&c->tparams, &c->ntparams, &c->captp, fn->syms[i]);
    r = resolve_type(c, fn->type);
    free(c->tparams);
    c->tparams = save; c->ntparams = ns; c->captp = cap;
    return r;
}

static Ty check_call(Ck *c, Node *call, int extra, int infer_args) {
    Node *callee = call->a;
    int i;
    if (infer_args) {
        for (i = 0; i < call->l1.n; i++) {
            Node *a = call->l1.items[i];
            infer(c, (a->kind == N_UNARY && a->op == TK_DOTDOT) ? a->a : a);
        }
        for (i = 0; i < call->l2.n; i++) infer(c, call->l2.items[i]);
    }
    if (callee->kind == N_IDENT) {
        Bind *b = use_name(c, callee, callee->name);
        if (!b) return ty(TY_ANY);
        if (b->kind == BK_BUILTIN) return builtin_ret(b->name->name);
        if (b->kind == BK_FN && b->decl && b->decl->kind == N_FN && !b->ambiguous &&
            !symin(c->assigned, c->nassigned, b->name)) {
            Node *fn = b->decl;
            check_args_against(c, call, fn, extra);
            return fn_ret_type(c, fn);
        }
        if (b->kind == BK_MACRO && b->decl) {
            Node *m = b->decl;
            if (call->l1.n + extra != m->nsyms && !extra) {
                diag(c, "error", "arg-count", call, "a macro call is only expanded when the argument count matches",
                     "macro '%s' takes %d argument%s but %d %s given", m->name->name, m->nsyms, m->nsyms == 1 ? "" : "s",
                     call->l1.n, call->l1.n == 1 ? "was" : "were");
            }
            return ty(TY_ANY);
        }
        if (b->kind == BK_CLASS && class_find(c, b->name)) return ty_cls(b->name);
        return ty(TY_ANY);
    }
    if (callee->kind == N_MEMBER && callee->a->kind == N_IDENT) {
        Bind *b = use_name(c, callee->a, callee->a->name);
        if (b && b->kind == BK_CLASS) {
            ClassInfo *ci = class_find(c, b->name);
            if (ci) {
                for (i = 0; i < ci->decl->l2.n; i++) {
                    Node *m = ci->decl->l2.items[i];
                    if (m->name == callee->name) {
                        Ty r = fn_ret_type(c, m);
                        if (r.k == TY_ANY && !strcmp(callee->name->name, "new")) return ty_cls(b->name);
                        return r;
                    }
                }
            }
        }
        return ty(TY_ANY);
    }
    infer(c, callee);
    return ty(TY_ANY);
}

/* ── closures and functions ── */
typedef struct FnCtx {
    int in_fn, has_ret, loops, nlabels, ntparams, in_actor;
    Ty ret;
} FnCtx;
static void fnctx_save(Ck *c, FnCtx *s) {
    s->in_fn = c->in_fn; s->has_ret = c->has_ret; s->ret = c->ret; s->loops = c->loops; s->nlabels = c->nlabels;
    s->ntparams = c->ntparams; s->in_actor = c->in_actor;
}
static void fnctx_restore(Ck *c, FnCtx *s) {
    c->in_fn = s->in_fn; c->has_ret = s->has_ret; c->ret = s->ret; c->loops = s->loops; c->nlabels = s->nlabels;
    c->ntparams = s->ntparams; c->in_actor = s->in_actor;
}

static void define_params(Ck *c, NodeList *params) {
    int i, j;
    for (i = 0; i < params->n; i++) {
        Node *p = params->items[i];
        Bind *b;
        if (p->a) infer(c, p->a);
        if (p->nsyms) {
            for (j = 0; j < p->nsyms; j++) { b = define_here(c, p->syms[j], BK_PARAM, p); b->used = 1; }
            continue;
        }
        b = define_here(c, p->name, BK_PARAM, p);
        b->used = 1;
        b->ty = (p->flags & NF_VARIADIC) ? ty(TY_LIST) : resolve_type(c, p->type);
    }
}

static void check_fn(Ck *c, Node *fn, Node *owner) {
    FnCtx save;
    int i;
    fnctx_save(c, &save);
    c->fdepth++;
    scope_push(c, SC_FN);
    if (owner) for (i = 0; i < owner->nsyms; i++) sympush(&c->tparams, &c->ntparams, &c->captp, owner->syms[i]);
    for (i = 0; i < fn->nsyms; i++) sympush(&c->tparams, &c->ntparams, &c->captp, fn->syms[i]);
    c->in_fn = 1;
    c->in_actor = owner && owner->kind == N_ACTOR;
    c->loops = 0;
    c->nlabels = 0;
    c->has_ret = fn->type != NULL && !(fn->type->name && !strcmp(fn->type->name->name, "Self"));
    c->ret = resolve_type(c, fn->type);
    if (owner) { Bind *b = define_here(c, sym_c("self"), BK_PARAM, fn); b->used = 1; }
    define_params(c, &fn->l1);
    if ((fn->flags & NF_HASBODY) && fn->a) {
        predeclare(c->sc, &fn->a->l1);
        check_list(c, &fn->a->l1);
    }
    scope_pop(c);
    c->fdepth--;
    fnctx_restore(c, &save);
}

static void check_closure(Ck *c, Node *n) {
    FnCtx save;
    fnctx_save(c, &save);
    c->fdepth++;
    scope_push(c, SC_FN);
    c->in_fn = 1;
    c->loops = 0;
    c->nlabels = 0;
    c->has_ret = n->type != NULL;
    c->ret = resolve_type(c, n->type);
    define_params(c, &n->l1);
    if (n->a->kind == N_BLOCK) {
        predeclare(c->sc, &n->a->l1);
        check_list(c, &n->a->l1);
    } else infer(c, n->a);
    scope_pop(c);
    c->fdepth--;
    fnctx_restore(c, &save);
}

/* fields of a class (including ancestors); *known is 0 if the hierarchy is not fully
   known or declares no fields at all (dynamic-style classes) */
static int class_has_field(Ck *c, Sym *cls, Sym *field, int *known) {
    int guard = 0, i, nfields = 0;
    Sym *start = cls;
    *known = 1;
    while (cls && guard++ < 64) {
        ClassInfo *ci = class_find(c, cls);
        if (!ci) break;
        nfields += ci->decl->l1.n;
        if (!ci->decl->str) break;
        cls = sym_c(ci->decl->str);
    }
    if (!nfields) { *known = 0; return 0; }
    cls = start;
    guard = 0;
    while (cls && guard++ < 64) {
        ClassInfo *ci = class_find(c, cls);
        Node *d;
        if (!ci) { *known = 0; return 0; }
        d = ci->decl;
        if (d->kind == N_ENUM || d->kind == N_INTERFACE) { *known = 0; return 0; }
        for (i = 0; i < d->l1.n; i++) if (d->l1.items[i]->name == field) return 1;
        for (i = 0; i < d->l2.n; i++) if (d->l2.items[i]->name == field) return 1;
        if (!d->str) return 0;
        cls = sym_c(d->str);
    }
    *known = 0;
    return 0;
}

/* ── binary operators ── */
static Ty check_binop(Ck *c, Node *n, Ty l, Ty r) {
    int op = n->op;
    char b1[64], b2[64];
    int lk = l.nullable ? TY_ANY : l.k, rk = r.nullable ? TY_ANY : r.k;
    int known = lk != TY_ANY && rk != TY_ANY && lk != TY_CLASS && rk != TY_CLASS && lk != TY_TENSOR && rk != TY_TENSOR &&
                lk != TY_MODULE && rk != TY_MODULE;
    switch (op) {
    case TK_EQEQ: case TK_BANGEQ: case TK_LT: case TK_GT: case TK_LTEQ: case TK_GTEQ:
        return ty(TY_BOOL);
    case TK_AMPAMP: case TK_PIPEPIPE:
        return (lk == rk && lk != TY_ANY) ? ty(lk) : ty(TY_ANY);
    case TK_CHANOP:
        return ty(TY_NONE);
    case TK_PLUS:
        if (lk == TY_STR) return ty(TY_STR);
        if (rk == TY_STR && known) return ty(TY_STR);
        if (!known) return ty(TY_ANY);
        if (is_num(lk) && is_num(rk)) return ty((lk == TY_FLOAT || rk == TY_FLOAT) ? TY_FLOAT : TY_INT);
        if ((lk == TY_LIST || lk == TY_TUPLE) && (rk == TY_LIST || rk == TY_TUPLE)) return ty(lk);
        if (lk == TY_MAP && rk == TY_MAP) return ty(TY_MAP);
        break;
    case TK_STAR:
        if (!known) return ty(TY_ANY);
        if (is_num(lk) && is_num(rk)) return ty((lk == TY_FLOAT || rk == TY_FLOAT) ? TY_FLOAT : TY_INT);
        if ((lk == TY_STR || lk == TY_LIST || lk == TY_TUPLE) && (rk == TY_INT || rk == TY_BOOL)) return ty(lk);
        if ((rk == TY_STR || rk == TY_LIST || rk == TY_TUPLE) && (lk == TY_INT || lk == TY_BOOL)) return ty(rk);
        break;
    case TK_MINUS: case TK_SLASH: case TK_PERCENT: case TK_STARSTAR:
        if ((op == TK_SLASH || op == TK_PERCENT) && n->b &&
            ((n->b->kind == N_INT && n->b->lit.u.i == 0) || (n->b->kind == N_FLOAT && n->b->lit.u.f == 0)))
            diag(c, "warning", "division-by-zero", n, NULL, "%s by zero", op == TK_SLASH ? "division" : "modulo");
        if (!known) return ty(TY_ANY);
        if (is_num(lk) && is_num(rk)) return ty((lk == TY_FLOAT || rk == TY_FLOAT) ? TY_FLOAT : TY_INT);
        break;
    case TK_AMP: case TK_PIPE: case TK_CARET: case TK_LSHIFT: case TK_RSHIFT:
        if (!known) return ty(TY_ANY);
        if ((lk == TY_INT || lk == TY_BOOL) && (rk == TY_INT || rk == TY_BOOL)) return ty(TY_INT);
        break;
    default:
        return ty(TY_ANY);
    }
    diag(c, "warning", "type-mismatch", n, NULL, "unsupported operand types for %s: %s and %s", tok_op_str(op),
         ty_name(l, b1, sizeof b1), ty_name(r, b2, sizeof b2));
    return ty(TY_ANY);
}

static void check_map_keys(Ck *c, Node *n) {
    int i, j;
    for (i = 0; i < n->l1.n; i++) {
        Node *a = n->l1.items[i];
        if (!(a->kind == N_STR || a->kind == N_INT || a->kind == N_BOOL)) continue;
        for (j = 0; j < i; j++) {
            Node *b = n->l1.items[j];
            int same = 0;
            if (a->kind != b->kind) continue;
            if (a->kind == N_STR) same = AS_STR(a->lit)->len == AS_STR(b->lit)->len && !memcmp(AS_STR(a->lit)->data, AS_STR(b->lit)->data, (size_t)AS_STR(a->lit)->len);
            else same = a->lit.u.i == b->lit.u.i;
            if (same) {
                char hint[64];
                snprintf(hint, sizeof hint, "first occurrence at line %d", b->line);
                diag(c, "warning", "duplicate-key", a, hint, "duplicate key in map literal; the later value wins");
                break;
            }
        }
    }
}

static Ty infer(Ck *c, Node *n) {
    int i;
    if (!n) return ty(TY_NONE);
    switch (n->kind) {
    case N_INT: return ty(TY_INT);
    case N_FLOAT: return ty(TY_FLOAT);
    case N_BOOL: return ty(TY_BOOL);
    case N_STR: return ty(TY_STR);
    case N_NONE: return ty(TY_NONE);
    case N_FSTR: case N_SHELL: case N_SQL:
        for (i = 0; i < n->l1.n; i++) if (n->l1.items[i]->kind == N_FPART) infer(c, n->l1.items[i]->a);
        return ty(n->kind == N_FSTR ? TY_STR : TY_ANY);
    case N_ARRAY:
        for (i = 0; i < n->l1.n; i++) infer(c, n->l1.items[i]);
        return ty(TY_LIST);
    case N_MAP:
        for (i = 0; i < n->l1.n; i++) { infer(c, n->l1.items[i]); infer(c, n->l2.items[i]); }
        check_map_keys(c, n);
        return ty(TY_MAP);
    case N_TUPLE:
        for (i = 0; i < n->l1.n; i++) infer(c, n->l1.items[i]);
        return ty(TY_TUPLE);
    case N_IDENT: {
        Bind *b = use_name(c, n, n->name);
        if (!b) return ty(TY_ANY);
        if (b->kind == BK_FN) return ty(TY_FN);
        if (b->kind == BK_MODULE || b->kind == BK_IMPORT) return ty(TY_MODULE);
        return b->ty;
    }
    case N_MEMBER: case N_OPTMEMBER:
        infer(c, n->a);
        return ty(TY_ANY);
    case N_INDEX: case N_OPTINDEX: {
        Ty a = infer(c, n->a);
        infer(c, n->b);
        return (n->kind == N_INDEX && a.k == TY_STR && !a.nullable) ? ty(TY_STR) : ty(TY_ANY);
    }
    case N_SLICE: {
        Ty a = infer(c, n->a);
        infer(c, n->b); infer(c, n->c); if (n->d) infer(c, n->d);
        return (a.k == TY_STR || a.k == TY_LIST) && !a.nullable ? ty(a.k) : ty(TY_ANY);
    }
    case N_CALL: return check_call(c, n, 0, 1);
    case N_CLOSURE: check_closure(c, n); return ty(TY_FN);
    case N_TERNARY: {
        Ty t, e;
        infer(c, n->a);
        t = infer(c, n->b);
        e = infer(c, n->c);
        return (t.k == e.k && t.cls == e.cls && t.nullable == e.nullable) ? t : ty(TY_ANY);
    }
    case N_CAST:
        infer(c, n->a);
        if (n->flags & NF_NOT) return ty(TY_BOOL);
        return resolve_type(c, n->type);
    case N_PIPE: {
        infer(c, n->a);
        if (n->b->kind == N_CALL) return check_call(c, n->b, 1, 1);
        if (n->b->kind == N_IDENT) {
            Bind *b = use_name(c, n->b, n->b->name);
            if (b && b->kind == BK_BUILTIN) return builtin_ret(b->name->name);
            if (b && b->kind == BK_FN && b->decl && b->decl->kind == N_FN) {
                Node fake;
                memset(&fake, 0, sizeof fake);
                fake.kind = N_CALL;
                fake.line = n->line; fake.col = n->col;
                if (!b->ambiguous && !symin(c->assigned, c->nassigned, b->name)) check_args_against(c, &fake, b->decl, 1);
                return fn_ret_type(c, b->decl);
            }
            return ty(TY_ANY);
        }
        infer(c, n->b);
        return ty(TY_ANY);
    }
    case N_SOME: infer(c, n->a); return ty(TY_OPT);
    case N_OK: case N_ERR: infer(c, n->a); return ty(TY_RES);
    case N_PROPAGATE: case N_AWAIT: case N_REF: case N_DEREF: case N_SPAWN:
        infer(c, n->a);
        return ty(TY_ANY);
    case N_SIZEOF: return ty(TY_INT);
    case N_STRUCTLIT: {
        Bind *b = use_name(c, n, n->name);
        for (i = 0; i < n->l1.n; i++) infer(c, n->l1.items[i]);
        if (n->a) infer(c, n->a);
        if (b && b->kind == BK_CLASS && class_find(c, n->name)) {
            for (i = 0; i < n->nsyms; i++) {
                int known;
                if (!class_has_field(c, n->name, n->syms[i], &known) && known)
                    diag(c, "warning", "unknown-field", n->l1.items[i], NULL, "'%s' has no field named '%s'", n->name->name, n->syms[i]->name);
            }
            return ty_cls(n->name);
        }
        return ty(TY_ANY);
    }
    case N_RANGE: infer(c, n->a); infer(c, n->b); return ty(TY_RANGE);
    case N_COALESCE: {
        Ty a = infer(c, n->a), b = infer(c, n->b);
        if (a.k == TY_NONE) return b;
        if (a.k == b.k && a.cls == b.cls) { a.nullable = b.nullable; return a; }
        return ty(TY_ANY);
    }
    case N_COMPTIME:
        if (n->a->kind == N_BLOCK) check_block_scope(c, n->a);
        else infer(c, n->a);
        return ty(TY_ANY);
    case N_IN: infer(c, n->a); infer(c, n->b); return ty(TY_BOOL);
    case N_BINOP: {
        Ty l = infer(c, n->a), r = infer(c, n->b);
        return check_binop(c, n, l, r);
    }
    case N_UNARY: {
        Ty a = infer(c, n->a);
        if (n->op == TK_BANG) return ty(TY_BOOL);
        if (n->op == TK_TILDE) return ty(TY_INT);
        if (n->op == TK_MINUS && (a.k == TY_INT || a.k == TY_FLOAT) && !a.nullable) return a;
        return ty(TY_ANY);
    }
    case N_IF: check_stmt(c, n); return ty(TY_ANY);
    case N_MATCH: infer(c, n->a); return check_arms(c, n, 0);
    case N_BLOCK: check_block_scope(c, n); return ty(TY_ANY);
    case N_UNSAFE: check_block_scope(c, n->a); return ty(TY_ANY);
    default:
        check_stmt(c, n);
        return ty(TY_ANY);
    }
}

/* ── statements ── */
static void assign_target(Ck *c, Node *t, Node *stmt, Ty vt) {
    if (t->kind == N_IDENT) {
        Bind *pending, *b;
        int k;
        for (k = 0; KEYWORD_NAMES[k]; k++) if (!strcmp(t->name->name, KEYWORD_NAMES[k])) return;
        b = lookup_raw(c, t->name, &pending, NULL);
        if (b) {
            if (stmt->op != TK_EQ) b->used = 1;
            if ((b->kind == BK_LET || b->kind == BK_CONST) && b->defined) {
                char hint[200];
                if (b->reported) return;   /* one report per binding: the fix is at the declaration */
                b->reported = 1;
                snprintf(hint, sizeof hint, "declare '%s' with 'var' instead of '%s' (line %d)", t->name->name,
                         b->kind == BK_CONST ? "const" : "let", b->line);
                diag(c, "error", "immutable-assign", t, b->kind == BK_CONST ? NULL : hint, "cannot reassign immutable %s '%s'",
                     b->kind == BK_CONST ? "constant" : "variable", t->name->name);
                return;
            }
            if (stmt->op == TK_EQ && b->kind == BK_VAR && b->decl && b->decl->kind == N_LET && b->decl->type) {
                Ty d = resolve_type(c, b->decl->type);
                if (!compatible(c, d, vt)) {
                    char b1[64], b2[64];
                    diag(c, "warning", "type-mismatch", stmt, NULL, "'%s' is declared as %s but assigned %s", t->name->name,
                         ty_name(d, b1, sizeof b1), ty_name(vt, b2, sizeof b2));
                }
            }
            return;
        }
        if (stmt->op != TK_EQ) {
            /* compound assignment reads the variable first */
            use_name(c, t, t->name);
            return;
        }
        {
            Bind *nb = bind_find_local(c->sc, t->name);
            if (!nb) nb = bind_add(c->sc, t->name, BK_VAR, t);
            nb->defined = 1;
            nb->implicit = 1;
            nb->kind = BK_VAR;
            nb->ty = ty(TY_ANY);
        }
        return;
    }
    if (t->kind == N_TUPLE) {
        int i;
        for (i = 0; i < t->l1.n; i++) assign_target(c, t->l1.items[i], stmt, ty(TY_ANY));
        return;
    }
    if (t->kind == N_MEMBER || t->kind == N_OPTMEMBER) { infer(c, t->a); return; }
    if (t->kind == N_INDEX) { infer(c, t->a); infer(c, t->b); return; }
    if (t->kind == N_DEREF) { infer(c, t->a); return; }
    infer(c, t);
}

static void check_classlike(Ck *c, Node *n) {
    int i;
    Scope *s;
    FnCtx save;
    if ((n->kind == N_CLASS || n->kind == N_ACTOR) && n->str) {
        Sym *ps = sym_c(n->str);
        Node at;
        memset(&at, 0, sizeof at);
        at.line = n->line; at.col = n->col;
        use_name(c, &at, ps);
    }
    if (n->kind != N_IMPL) define_here(c, n->name, BK_CLASS, n)->decl = n;
    if (n->kind == N_ENUM) {
        for (i = 0; i < n->l1.n; i++) {
            Node *v = n->l1.items[i];
            Bind *b = bind_find_local(c->sc, v->name);
            if (b && b->kind == BK_VARIANT) b->defined = 1;
            if (v->a) infer(c, v->a);
        }
    }
    /* field defaults are evaluated when an instance is created */
    fnctx_save(c, &save);
    c->fdepth++;
    s = scope_push(c, SC_CLASS);
    s->warn_unused = 0;
    for (i = 0; i < n->nsyms; i++) sympush(&c->tparams, &c->ntparams, &c->captp, n->syms[i]);
    c->in_fn = 1;
    c->loops = 0;
    if (n->kind != N_ENUM)
        for (i = 0; i < n->l1.n; i++) if (n->l1.items[i]->a) infer(c, n->l1.items[i]->a);
    scope_pop(c);
    c->fdepth--;
    fnctx_restore(c, &save);
    for (i = 0; i < n->l2.n; i++) {
        Node *m = n->l2.items[i];
        if (m->kind == N_FN) check_fn(c, m, n);
    }
    if (n->kind == N_IMPL) {
        Bind *b = lookup_raw(c, n->name, NULL, NULL);
        if (b) b->used = 1;
    }
}

static void check_stmt(Ck *c, Node *s) {
    int i;
    switch (s->kind) {
    case N_LET: case N_CONST: {
        Ty ann = resolve_type(c, s->type), vt = ty(TY_ANY);
        if (s->a) vt = infer(c, s->a);
        if (s->a && s->type && !compatible(c, ann, vt)) {
            char b1[64], b2[64];
            diag(c, "warning", "type-mismatch", s->a, NULL, "%s'%s' is declared as %s but initialised with %s",
                 s->kind == N_CONST ? "constant " : "", s->name->name, ty_name(ann, b1, sizeof b1), ty_name(vt, b2, sizeof b2));
        }
        for (i = 0; i < s->nsyms; i++) {
            int kind = s->kind == N_CONST ? BK_CONST : (s->flags & NF_MUTABLE) ? BK_VAR : BK_LET;
            Bind *b = define_here(c, s->syms[i], kind, s);
            b->decl = s;
            if (s->nsyms > 1) b->ty = ty(TY_ANY);
            else if (s->type) b->ty = ann;
            else if (kind == BK_VAR) b->ty = ty(TY_ANY);
            else b->ty = vt.k == TY_NONE ? ty(TY_ANY) : vt;
        }
        return;
    }
    case N_ASSIGN: {
        Ty vt = infer(c, s->b);
        if (s->op != TK_EQ && s->a->kind != N_IDENT) infer(c, s->a);
        assign_target(c, s->a, s, vt);
        return;
    }
    case N_EXPR: infer(c, s->a); return;
    case N_RETURN: {
        Ty vt = s->a ? infer(c, s->a) : ty(TY_NONE);
        if (c->in_fn && c->has_ret && !compatible(c, c->ret, vt)) {
            char b1[64], b2[64];
            diag(c, "warning", "return-type", s->a ? s->a : s, NULL, "function is declared to return %s but returns %s",
                 ty_name(c->ret, b1, sizeof b1), ty_name(vt, b2, sizeof b2));
        }
        return;
    }
    case N_BREAK: case N_CONTINUE: {
        const char *kw = s->kind == N_BREAK ? "break" : "continue";
        if (c->loops == 0) {
            diag(c, "error", "break-outside-loop", s, c->in_fn ? "a loop outside the enclosing function does not count" : NULL,
                 "'%s' outside of a loop", kw);
            return;
        }
        if (s->name && !symin(c->labels, c->nlabels, s->name))
            diag(c, "error", "undefined-label", s, NULL, "no enclosing loop is labelled '%s'", s->name->name);
        return;
    }
    case N_DEFER: case N_GO: {
        int sl = c->loops, sn = c->nlabels;
        c->loops = 0; c->nlabels = 0;
        if (s->a->kind == N_BLOCK) check_block_scope(c, s->a);
        else infer(c, s->a);
        c->loops = sl; c->nlabels = sn;
        return;
    }
    case N_IF:
        infer(c, s->a);
        check_block_scope(c, s->b);
        for (i = 0; i < s->l1.n; i++) { infer(c, s->l1.items[i]->a); check_block_scope(c, s->l1.items[i]->b); }
        if (s->c) check_block_scope(c, s->c);
        return;
    case N_WHILE:
        infer(c, s->a);
        push_loop(c, s);
        check_block_scope(c, s->b);
        pop_loop(c);
        return;
    case N_DOWHILE:
        push_loop(c, s);
        check_block_scope(c, s->b);
        pop_loop(c);
        infer(c, s->a);
        return;
    case N_FORIN:
        infer(c, s->a);
        scope_push(c, SC_BLOCK);
        for (i = 0; i < s->nsyms; i++) { Bind *b = define_here(c, s->syms[i], BK_LOOP, s); b->used = 1; }
        push_loop(c, s);
        check_block_scope(c, s->b);
        pop_loop(c);
        scope_pop(c);
        return;
    case N_FORC:
        scope_push(c, SC_BLOCK);
        if (s->a) {
            if (s->a->kind == N_LET) {
                Bind *b;
                Ty vt = s->a->a ? infer(c, s->a->a) : ty(TY_ANY);
                (void)vt;
                b = define_here(c, s->a->name, BK_VAR, s->a);
                b->used = 1;
            } else check_stmt(c, s->a);
        }
        if (s->b) infer(c, s->b);
        push_loop(c, s);
        check_block_scope(c, s->d);
        if (s->c) { if (s->c->kind == N_ASSIGN) check_stmt(c, s->c); else infer(c, s->c); }
        pop_loop(c);
        scope_pop(c);
        return;
    case N_UNSAFE: check_block_scope(c, s->a); return;
    case N_RECEIVE:
        if (!c->in_actor)
            diag(c, "error", "receive-outside-actor", s, "move the receive into a method of an 'actor'",
                 "'receive' can only be used inside an actor method");
        if (s->a) infer(c, s->a);
        check_arms(c, s, 1);
        return;
    case N_PYBLOCK: {
        Scope *sc;
        for (sc = c->sc; sc; sc = sc->parent) {
            int k;
            sc->pyblock = 1;
            for (k = 0; k < sc->n; k++) sc->b[k].used = 1;
        }
        return;
    }
    case N_FN: {
        Bind *b = bind_find_local(c->sc, s->name);
        if (b && b->kind == BK_FN) b->defined = 1;
        else { b = define_here(c, s->name, BK_FN, s); b->decl = s; b->ty = ty(TY_FN); }
        check_fn(c, s, NULL);
        return;
    }
    case N_CLASS: case N_STRUCT: case N_ACTOR: case N_INTERFACE: case N_ENUM: case N_IMPL:
        check_classlike(c, s);
        return;
    case N_IMPORT: {
        Sym *alias = s->name;
        if (!alias) {
            const char *path = s->str ? s->str : "";
            const char *b = path_basename(path);
            char buf[256];
            size_t bl;
            if (s->lit.t == T_STR) {
                const char *lang = AS_STR(s->lit)->data;
                if (!strcmp(lang, "python") || !strcmp(lang, "java")) { const char *dot = strrchr(path, '.'); b = dot ? dot + 1 : path; }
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
            } else if (s->flags & NF_PAREN) {
                const char *dot = strrchr(path, '.');
                snprintf(buf, sizeof buf, "%s", dot ? dot + 1 : path);
            } else {
                snprintf(buf, sizeof buf, "%s", b);
                bl = strlen(buf);
                if (bl > 3 && !strcmp(buf + bl - 3, ".wk")) buf[bl - 3] = 0;
            }
            alias = sym_c(buf);
        }
        {
            Bind *b = define_here(c, alias, BK_IMPORT, s);
            b->ty = ty(TY_MODULE);
            b->used = 1;
        }
        return;
    }
    case N_MODULE: {
        Scope *ms;
        ms = scope_push(c, SC_MODULE);
        ms->warn_unused = 0;
        predeclare(ms, &s->a->l1);
        check_list(c, &s->a->l1);
        scope_pop(c);
        define_here(c, s->name, BK_MODULE, s);
        return;
    }
    case N_MACRO: return;   /* bodies are checked at their expansion sites */
    case N_BLOCK: check_block_scope(c, s); return;
    default:
        infer(c, s);
        return;
    }
}

static const char *dead_kw(Node *s) { return s->kind == N_RETURN ? "return" : s->kind == N_BREAK ? "break" : "continue"; }

static void check_list(Ck *c, NodeList *l) {
    int i, dead = 0;
    Node *dead_stmt = NULL;
    for (i = 0; i < l->n; i++) {
        Node *s = l->items[i];
        if (dead && dead_stmt == NULL) dead_stmt = l->items[i - 1];
        if (dead == 1 && !(s->kind == N_FN && c->sc->kind == SC_TOP)) {   /* top-level fns are hoisted */
            diag(c, "warning", "unreachable", s, NULL, "unreachable code after '%s'", dead_kw(dead_stmt));
            dead = 2;
        }
        check_stmt(c, s);
        if (!dead && (s->kind == N_RETURN || s->kind == N_BREAK || s->kind == N_CONTINUE)) dead = 1;
    }
}

static int diag_cmp(const void *a, const void *b) {
    const Diag *x = (const Diag *)a, *y = (const Diag *)b;
    if (x->line != y->line) return x->line < y->line ? -1 : 1;
    if (x->col != y->col) return x->col < y->col ? -1 : 1;
    return 0;
}

int check_program(Program *p, Diag **diags, int *ndiags) {
    Ck c;
    Scope *bs;
    int i;
    memset(&c, 0, sizeof c);
    c.p = p;
    c.file = p->file;
    /* pre-passes */
    collect_assigned(&c, p->root);
    collect_classes(&c, p->root);
    for (i = 0; i < p->root->l1.n; i++) {
        Node *s = p->root->l1.items[i];
        if (s->kind == N_MACRO) collect_idents(&c, s->a);
    }
    /* builtin scope */
    bs = scope_push(&c, SC_BUILTIN);
    bs->warn_unused = 0;
    for (i = 0; BUILTIN_FNS[i]; i++) { Bind *b = bind_add(bs, sym_c(BUILTIN_FNS[i]), BK_BUILTIN, NULL); b->defined = 1; b->ty = ty(TY_FN); }
    for (i = 0; BUILTIN_MODULES[i]; i++) { Bind *b = bind_add(bs, sym_c(BUILTIN_MODULES[i]), BK_BUILTIN, NULL); b->defined = 1; b->ty = ty(TY_MODULE); }
    /* program scope */
    scope_push(&c, SC_TOP)->warn_unused = 0;
    predeclare(c.sc, &p->root->l1);
    check_list(&c, &p->root->l1);
    scope_pop(&c);
    scope_pop(&c);
    /* stable insertion sort by position */
    for (i = 1; i < c.nd; i++) {
        Diag t = c.d[i];
        int j = i - 1;
        while (j >= 0 && diag_cmp(&c.d[j], &t) > 0) { c.d[j + 1] = c.d[j]; j--; }
        c.d[j + 1] = t;
    }
    free(c.tparams); free(c.labels); free(c.macro_refs); free(c.assigned); free(c.cls);
    *diags = c.d;
    *ndiags = c.nd;
    return c.nerr;
}

/* one diagnostic as a JSON object (waka check --json, libwaka) */
void diag_json(SB *sb, const Diag *d) {
    sb_puts(sb, "{\"severity\":");
    json_escape(sb, d->severity ? d->severity : "error", (size_t)-1);
    sb_puts(sb, ",\"code\":");
    json_escape(sb, d->code ? d->code : "error", (size_t)-1);
    sb_puts(sb, ",\"message\":");
    json_escape(sb, d->message ? d->message : "", (size_t)-1);
    sb_puts(sb, ",\"file\":");
    json_escape(sb, d->file ? d->file : "", (size_t)-1);
    sb_printf(sb, ",\"line\":%d,\"col\":%d", d->line, d->col);
    if (d->hint) { sb_puts(sb, ",\"hint\":"); json_escape(sb, d->hint, (size_t)-1); }
    sb_putc(sb, '}');
}
