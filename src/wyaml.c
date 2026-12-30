/*
 * wyaml.c - self-contained YAML 1.1 reader/writer (PyYAML-compatible subset).
 *
 * The scanner, parser and emitter are close ports of PyYAML's pure-Python
 * implementation (scanner.py, parser.py, composer.py, constructor.py,
 * resolver.py, emitter.py) so that results match yaml.safe_load and
 * yaml.dump(default_flow_style=False, allow_unicode=True).
 *
 * Plain C99, no VLAs, no POSIX/GNU functions, no global mutable state.
 */
#include "wyaml.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <setjmp.h>
#include <locale.h>
#include <float.h>
#include <math.h>
#include <limits.h>
#include <stdint.h>

typedef uint32_t ucs;

/* ====================================================================== */
/* Generic helpers                                                         */
/* ====================================================================== */

static char *wy_strndup_(const char *s, size_t n)
{
    char *d = (char *)malloc(n + 1);
    if (!d) return NULL;
    if (n) memcpy(d, s, n);
    d[n] = '\0';
    return d;
}

/* UTF-8 encode one code point (surrogates encoded as 3 bytes). Returns length. */
static int utf8_put(char *o, ucs c)
{
    if (c < 0x80) { o[0] = (char)c; return 1; }
    if (c < 0x800) {
        o[0] = (char)(0xC0 | (c >> 6));
        o[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        o[0] = (char)(0xE0 | (c >> 12));
        o[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        o[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (c >> 18));
    o[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((c >> 6) & 0x3F));
    o[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

/* Strict UTF-8 decode of one sequence. Returns bytes consumed, 0 if invalid. */
static size_t utf8_get(const unsigned char *s, size_t n, ucs *out)
{
    ucs c;
    size_t need, i;
    if (n == 0) return 0;
    c = s[0];
    if (c < 0x80) { *out = c; return 1; }
    if (c >= 0xC2 && c <= 0xDF) { need = 1; c &= 0x1F; }
    else if (c >= 0xE0 && c <= 0xEF) { need = 2; c &= 0x0F; }
    else if (c >= 0xF0 && c <= 0xF4) { need = 3; c &= 0x07; }
    else return 0;
    if (n < need + 1) return 0;
    for (i = 1; i <= need; i++) {
        if ((s[i] & 0xC0) != 0x80) return 0;
        c = (c << 6) | (s[i] & 0x3F);
    }
    if (need == 2 && (c < 0x800 || (c >= 0xD800 && c <= 0xDFFF))) return 0;
    if (need == 3 && (c < 0x10000 || c > 0x10FFFF)) return 0;
    *out = c;
    return need + 1;
}

/* Locale-independent strtod: the text uses '.', the C library may want ','. */
static double c_strtod(const char *s, size_t len, int *ok)
{
    char buf[128];
    char *heap = NULL, *b, *end;
    const char *dp;
    size_t i;
    double v;
    struct lconv *lc = localeconv();
    dp = (lc && lc->decimal_point && lc->decimal_point[0]) ? lc->decimal_point : ".";
    if (len + 1 > sizeof(buf)) {
        heap = (char *)malloc(len + 1);
        if (!heap) { *ok = 0; return 0.0; }
        b = heap;
    } else {
        b = buf;
    }
    for (i = 0; i < len; i++) b[i] = (s[i] == '.') ? dp[0] : s[i];
    b[len] = '\0';
    v = strtod(b, &end);
    *ok = (len > 0 && end == b + len);
    free(heap);
    return v;
}

/* ====================================================================== */
/* Parser context: pooled allocations + longjmp error handling             */
/* ====================================================================== */

typedef union phdr {
    struct { union phdr *prev, *next; } l;
    long double a; void *b; long long c; double d;
} phdr;

typedef struct { size_t index; long line, column; } wmark;

typedef struct { char *d; size_t n, cap; } sbuf;

enum {
    T_STREAM_START, T_STREAM_END, T_DIRECTIVE, T_DOC_START, T_DOC_END,
    T_BSEQ_START, T_BMAP_START, T_BLOCK_END, T_FSEQ_START, T_FMAP_START,
    T_FSEQ_END, T_FMAP_END, T_BLOCK_ENTRY, T_FLOW_ENTRY, T_KEY, T_VALUE,
    T_ALIAS, T_ANCHOR, T_TAG, T_SCALAR
};

static const char *const tok_names[] = {
    "<stream start>", "<stream end>", "<directive>", "<document start>",
    "<document end>", "<block sequence start>", "<block mapping start>",
    "<block end>", "[", "{", "]", "}", "-", ",", "?", ":", "<alias>",
    "<anchor>", "<tag>", "<scalar>"
};

typedef struct {
    int type;
    wmark start, end;
    char *value; size_t vlen;   /* scalar text / anchor name / tag suffix / directive name */
    char *handle;               /* tag handle (NULL: none) / TAG directive handle */
    char *prefix;               /* TAG directive prefix */
    int plain, style;           /* scalar */
    long major, minor;          /* YAML directive */
} tok;

typedef struct {
    int active, required;
    size_t token_number, index;
    long line, column;
    wmark mark;
} skey;

/* tags after resolution */
enum {
    TG_STR, TG_NULL, TG_BOOL, TG_INT, TG_FLOAT, TG_MERGE, TG_TIMESTAMP, TG_VALUE,
    TG_YAML, TG_BINARY, TG_OMAP, TG_PAIRS, TG_SET, TG_SEQ, TG_MAP
};
static const char *const tag_names[] = {
    "str", "null", "bool", "int", "float", "merge", "timestamp", "value",
    "yaml", "binary", "omap", "pairs", "set", "seq", "map"
};

enum { K_SCALAR, K_SEQ, K_MAP };

typedef struct inode {
    int kind;
    int tag;                    /* TG_* */
    const char *value; size_t vlen;
    struct inode **kids;        /* seq: n items; map: 2n (key, value) */
    size_t n, cap;
    wmark start;
    int constructing;           /* recursion guard */
} inode;

typedef struct { const char *name; size_t len; inode *node; } anchor_ent;
typedef struct { char *handle; char *prefix; } taghandle;

typedef struct {
    jmp_buf jb;
    phdr *pool;
    char *err;
    int oom;

    /* reader */
    ucs *buf; size_t len;
    size_t ptr; long line, col;

    /* scanner */
    int done, flow_level, allow_simple_key;
    tok *toks; size_t ntok, captok;
    long indent; long *indents; size_t nind, capind;
    skey *sk; size_t nsk;

    /* parser / composer */
    size_t ti;
    taghandle *th; size_t nth, capth;
    anchor_ent *anchors; size_t nanch, capanch;
    inode **docs; size_t ndocs, capdocs;
    int depth;

    /* constructor */
    wy_node **reg; size_t nreg, capreg;
    wy_node **orph; size_t norph, caporph;
    size_t budget;
    size_t ninodes;
    wy_node *result;
} P;

#define MAX_DEPTH 1000

static void p_oom(P *p);

static void *p_alloc(P *p, size_t n)
{
    phdr *h;
    if (n > ((size_t)-1) - sizeof(phdr)) p_oom(p);
    h = (phdr *)malloc(sizeof(phdr) + n);
    if (!h) p_oom(p);
    h->l.prev = NULL;
    h->l.next = p->pool;
    if (p->pool) p->pool->l.prev = h;
    p->pool = h;
    return (void *)(h + 1);
}

static void *p_realloc(P *p, void *ptr, size_t n)
{
    phdr *h, *nh;
    if (!ptr) return p_alloc(p, n);
    if (n > ((size_t)-1) - sizeof(phdr)) p_oom(p);
    h = (phdr *)ptr - 1;
    nh = (phdr *)realloc(h, sizeof(phdr) + n);
    if (!nh) p_oom(p);
    if (nh != h) {
        if (nh->l.prev) nh->l.prev->l.next = nh; else p->pool = nh;
        if (nh->l.next) nh->l.next->l.prev = nh;
    }
    return (void *)(nh + 1);
}

static void p_free(P *p, void *ptr)
{
    phdr *h;
    if (!ptr) return;
    h = (phdr *)ptr - 1;
    if (h->l.prev) h->l.prev->l.next = h->l.next; else p->pool = h->l.next;
    if (h->l.next) h->l.next->l.prev = h->l.prev;
    free(h);
}

static void p_free_all(P *p)
{
    phdr *h = p->pool;
    while (h) {
        phdr *nx = h->l.next;
        free(h);
        h = nx;
    }
    p->pool = NULL;
}

/* grow a pooled array so that it can hold `need` elements */
static void *p_grow(P *p, void *arr, size_t *cap, size_t need, size_t elsz)
{
    size_t nc;
    if (need <= *cap) return arr;
    nc = *cap ? *cap : 8;
    while (nc < need) {
        if (nc > ((size_t)-1) / 2 / elsz) p_oom(p);
        nc *= 2;
    }
    arr = p_realloc(p, arr, nc * elsz);
    *cap = nc;
    return arr;
}

static void p_oom(P *p)
{
    p->oom = 1;
    free(p->err);
    p->err = wy_strndup_("out of memory", 13);
    longjmp(p->jb, 1);
}

static void fail(P *p, const char *context, const wmark *cm, const wmark *pm, const char *fmt, ...)
{
    char prob[600];
    char msg[1400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(prob, sizeof(prob), fmt, ap);
    va_end(ap);
    msg[0] = '\0';
    if (context) {
        if (cm && !(pm && cm->line == pm->line && cm->column == pm->column))
            snprintf(msg, sizeof(msg), "%s (line %ld, column %ld): ", context, cm->line + 1, cm->column + 1);
        else
            snprintf(msg, sizeof(msg), "%s: ", context);
    }
    if (pm)
        snprintf(msg + strlen(msg), sizeof(msg) - strlen(msg), "%s at line %ld, column %ld", prob, pm->line + 1, pm->column + 1);
    else
        snprintf(msg + strlen(msg), sizeof(msg) - strlen(msg), "%s", prob);
    free(p->err);
    p->err = wy_strndup_(msg, strlen(msg));
    longjmp(p->jb, 1);
}

/* repr() of a single character, roughly like Python */
static void crepr(ucs c, char *o)
{
    if (c == '\'') { strcpy(o, "\"'\""); return; }
    if (c == '\\') { strcpy(o, "'\\\\'"); return; }
    if (c == '\t') { strcpy(o, "'\\t'"); return; }
    if (c == '\n') { strcpy(o, "'\\n'"); return; }
    if (c == '\r') { strcpy(o, "'\\r'"); return; }
    if (c >= 0x20 && c < 0x7F) { o[0] = '\''; o[1] = (char)c; o[2] = '\''; o[3] = 0; return; }
    if (c < 0xA0) { sprintf(o, "'\\x%02x'", (unsigned)c); return; }
    if (c == 0x2028 || c == 0x2029 || c == 0xFEFF || (c >= 0xD800 && c <= 0xDFFF)) {
        sprintf(o, "'\\u%04x'", (unsigned)c);
        return;
    }
    {
        int k;
        o[0] = '\'';
        k = utf8_put(o + 1, c);
        o[1 + k] = '\'';
        o[2 + k] = 0;
    }
}

/* ---- string builder (pooled) ---- */
static void sb_reserve(P *p, sbuf *b, size_t extra)
{
    if (b->n + extra + 1 > b->cap) {
        size_t need = b->n + extra + 1;
        b->d = (char *)p_grow(p, b->d, &b->cap, need, 1);
    }
}
static void sb_cp(P *p, sbuf *b, ucs c)
{
    sb_reserve(p, b, 4);
    b->n += (size_t)utf8_put(b->d + b->n, c);
    b->d[b->n] = 0;
}
static void sb_cps(P *p, sbuf *b, const ucs *s, size_t n)
{
    size_t i;
    sb_reserve(p, b, n * 4);
    for (i = 0; i < n; i++) b->n += (size_t)utf8_put(b->d + b->n, s[i]);
    b->d[b->n] = 0;
}
static void sb_cat(P *p, sbuf *b, const sbuf *o)
{
    if (!o->n) return;
    sb_reserve(p, b, o->n);
    memcpy(b->d + b->n, o->d, o->n);
    b->n += o->n;
    b->d[b->n] = 0;
}
static char *sb_take(P *p, sbuf *b, size_t *len)
{
    if (!b->d) { b->d = (char *)p_alloc(p, 1); b->d[0] = 0; }
    *len = b->n;
    return b->d;
}

/* ====================================================================== */
/* Reader                                                                  */
/* ====================================================================== */

static void reader_init(P *p, const char *text, size_t len)
{
    const unsigned char *s = (const unsigned char *)text;
    size_t i = 0, n = 0;
    long line = 0, col = 0;
    if (len > ((size_t)-1) / sizeof(ucs) - 1) p_oom(p);
    p->buf = (ucs *)p_alloc(p, (len + 1) * sizeof(ucs));
    while (i < len) {
        ucs c;
        size_t k = utf8_get(s + i, len - i, &c);
        if (!k) {
            wmark m;
            m.index = n; m.line = line; m.column = col;
            fail(p, NULL, NULL, &m, "invalid UTF-8 byte 0x%02x in the input (byte offset %lu)",
                 (unsigned)s[i], (unsigned long)i);
        }
        if (!(c == '\t' || c == '\n' || c == '\r' || (c >= 0x20 && c <= 0x7E) || c == 0x85 ||
              (c >= 0xA0 && c <= 0xD7FF) || (c >= 0xE000 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0x10FFFF))) {
            wmark m;
            m.index = n; m.line = line; m.column = col;
            fail(p, NULL, NULL, &m, "unacceptable character #x%04x: special characters are not allowed", (unsigned)c);
        }
        p->buf[n++] = c;
        i += k;
        if (c == '\n' || c == 0x85 || c == 0x2028 || c == 0x2029 ||
            (c == '\r' && !(i < len && s[i] == '\n'))) { line++; col = 0; }
        else if (c != 0xFEFF) col++;
    }
    p->buf[n] = 0;
    p->len = n;
    p->ptr = 0; p->line = 0; p->col = 0;
}

static ucs peekc(const P *p, size_t k)
{
    size_t i = p->ptr + k;
    return i < p->len ? p->buf[i] : 0;
}
#define PEEK(k) peekc(p, (k))

static void fwd(P *p, size_t n)
{
    while (n-- && p->ptr < p->len) {
        ucs c = p->buf[p->ptr++];
        if (c == '\n' || c == 0x85 || c == 0x2028 || c == 0x2029 || (c == '\r' && peekc(p, 0) != '\n')) {
            p->line++;
            p->col = 0;
        } else if (c != 0xFEFF) {
            p->col++;
        }
    }
}

static wmark cur_mark(const P *p)
{
    wmark m;
    m.index = p->ptr; m.line = p->line; m.column = p->col;
    return m;
}

#define IS_BREAK(c) ((c) == '\r' || (c) == '\n' || (c) == 0x85 || (c) == 0x2028 || (c) == 0x2029)
#define IS_BREAKZ(c) ((c) == 0 || IS_BREAK(c))
#define IS_SPACEZ(c) ((c) == ' ' || IS_BREAKZ(c))
#define IS_BLANKZ(c) ((c) == ' ' || (c) == '\t' || IS_BREAKZ(c))
#define IS_DIGIT(c) ((c) >= '0' && (c) <= '9')
#define IS_HEX(c) (IS_DIGIT(c) || ((c) >= 'a' && (c) <= 'f') || ((c) >= 'A' && (c) <= 'F'))
#define IS_WORD(c) (IS_DIGIT(c) || ((c) >= 'A' && (c) <= 'Z') || ((c) >= 'a' && (c) <= 'z') || (c) == '-' || (c) == '_')

static int hexval(ucs c)
{
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    return (int)(c - 'A' + 10);
}

/* ====================================================================== */
/* Scanner (port of PyYAML scanner.py)                                     */
/* ====================================================================== */

static tok *tok_insert(P *p, size_t at, int type, wmark s, wmark e)
{
    tok *t;
    p->toks = (tok *)p_grow(p, p->toks, &p->captok, p->ntok + 1, sizeof(tok));
    if (at < p->ntok) memmove(p->toks + at + 1, p->toks + at, (p->ntok - at) * sizeof(tok));
    p->ntok++;
    t = &p->toks[at];
    memset(t, 0, sizeof(*t));
    t->type = type;
    t->start = s;
    t->end = e;
    return t;
}
static tok *tok_push(P *p, int type, wmark s, wmark e)
{
    return tok_insert(p, p->ntok, type, s, e);
}

static ucs scan_line_break(P *p)
{
    ucs c = PEEK(0);
    if (c == '\r' || c == '\n' || c == 0x85) {
        if (c == '\r' && PEEK(1) == '\n') fwd(p, 2); else fwd(p, 1);
        return '\n';
    }
    if (c == 0x2028 || c == 0x2029) { fwd(p, 1); return c; }
    return 0;
}

static int at_doc_separator(const P *p)
{
    ucs a = PEEK(0), b = PEEK(1), c = PEEK(2);
    return ((a == '-' && b == '-' && c == '-') || (a == '.' && b == '.' && c == '.')) && IS_BLANKZ(PEEK(3));
}

static void sk_ensure(P *p, int level)
{
    if ((size_t)level >= p->nsk) {
        size_t cap = p->nsk, i;
        p->sk = (skey *)p_grow(p, p->sk, &cap, (size_t)level + 1, sizeof(skey));
        for (i = p->nsk; i < cap; i++) memset(&p->sk[i], 0, sizeof(skey));
        p->nsk = cap;
    }
}

static void stale_possible_simple_keys(P *p)
{
    size_t lvl, top = (size_t)p->flow_level + 1;
    if (top > p->nsk) top = p->nsk;
    for (lvl = 0; lvl < top; lvl++) {
        skey *k = &p->sk[lvl];
        if (!k->active) continue;
        if (k->line != p->line || p->ptr - k->index > 1024) {
            if (k->required) {
                wmark m = cur_mark(p);
                fail(p, "while scanning a simple key", &k->mark, &m, "could not find expected ':'");
            }
            k->active = 0;
        }
    }
}

static void remove_possible_simple_key(P *p)
{
    skey *k;
    sk_ensure(p, p->flow_level);
    k = &p->sk[p->flow_level];
    if (k->active) {
        if (k->required) {
            wmark m = cur_mark(p);
            fail(p, "while scanning a simple key", &k->mark, &m, "could not find expected ':'");
        }
        k->active = 0;
    }
}

static void save_possible_simple_key(P *p)
{
    int required = !p->flow_level && p->indent == p->col;
    if (p->allow_simple_key) {
        skey *k;
        remove_possible_simple_key(p);
        k = &p->sk[p->flow_level];
        k->active = 1;
        k->required = required;
        k->token_number = p->ntok;
        k->index = p->ptr;
        k->line = p->line;
        k->column = p->col;
        k->mark = cur_mark(p);
    }
}

static void unwind_indent(P *p, long column)
{
    if (p->flow_level) return;
    while (p->indent > column) {
        wmark m = cur_mark(p);
        p->indent = p->indents[--p->nind];
        tok_push(p, T_BLOCK_END, m, m);
    }
}

static int add_indent(P *p, long column)
{
    if (p->indent < column) {
        p->indents = (long *)p_grow(p, p->indents, &p->capind, p->nind + 1, sizeof(long));
        p->indents[p->nind++] = p->indent;
        p->indent = column;
        return 1;
    }
    return 0;
}

static void scan_to_next_token(P *p)
{
    if (p->ptr == 0 && PEEK(0) == 0xFEFF) fwd(p, 1);
    for (;;) {
        while (PEEK(0) == ' ') fwd(p, 1);
        if (PEEK(0) == '#') {
            while (!IS_BREAKZ(PEEK(0))) fwd(p, 1);
        }
        if (scan_line_break(p)) {
            if (!p->flow_level) p->allow_simple_key = 1;
        } else {
            break;
        }
    }
}

/* ---- directives ---- */
static char *scan_directive_name(P *p, const wmark *sm, size_t *len)
{
    size_t length = 0;
    ucs ch = PEEK(length);
    sbuf b = {0, 0, 0};
    char r[16];
    while (IS_WORD(ch)) { length++; ch = PEEK(length); }
    if (!length) {
        wmark m = cur_mark(p);
        crepr(ch, r);
        fail(p, "while scanning a directive", sm, &m, "expected alphabetic or numeric character, but found %s", r);
    }
    sb_cps(p, &b, p->buf + p->ptr, length);
    fwd(p, length);
    ch = PEEK(0);
    if (!IS_SPACEZ(ch)) {
        wmark m = cur_mark(p);
        crepr(ch, r);
        fail(p, "while scanning a directive", sm, &m, "expected alphabetic or numeric character, but found %s", r);
    }
    return sb_take(p, &b, len);
}

static long scan_yaml_directive_number(P *p, const wmark *sm)
{
    ucs ch = PEEK(0);
    size_t length = 0;
    long v = 0;
    char r[16];
    if (!IS_DIGIT(ch)) {
        wmark m = cur_mark(p);
        crepr(ch, r);
        fail(p, "while scanning a directive", sm, &m, "expected a digit, but found %s", r);
    }
    while (IS_DIGIT(PEEK(length))) {
        if (v < 100000000L) v = v * 10 + (long)(PEEK(length) - '0');
        length++;
    }
    fwd(p, length);
    return v;
}

static ucs scan_uri_escapes(P *p, const char *name, const wmark *sm, sbuf *out)
{
    sbuf bytes = {0, 0, 0};
    wmark mark = cur_mark(p);
    size_t i;
    char r[16];
    while (PEEK(0) == '%') {
        int k;
        fwd(p, 1);
        for (k = 0; k < 2; k++) {
            if (!IS_HEX(PEEK((size_t)k))) {
                wmark m = cur_mark(p);
                crepr(PEEK((size_t)k), r);
                fail(p, name, sm, &m, "expected URI escape sequence of 2 hexadecimal numbers, but found %s", r);
            }
        }
        sb_reserve(p, &bytes, 1);
        bytes.d[bytes.n++] = (char)(hexval(PEEK(0)) * 16 + hexval(PEEK(1)));
        bytes.d[bytes.n] = 0;
        fwd(p, 2);
    }
    for (i = 0; i < bytes.n;) {
        ucs c;
        size_t k = utf8_get((const unsigned char *)bytes.d + i, bytes.n - i, &c);
        if (!k) fail(p, name, sm, &mark, "invalid UTF-8 in URI escape");
        i += k;
    }
    sb_cat(p, out, &bytes);
    p_free(p, bytes.d);
    return 0;
}

static char *scan_tag_uri(P *p, const char *name, const wmark *sm)
{
    sbuf b = {0, 0, 0};
    size_t length = 0, dummy;
    ucs ch = PEEK(length);
    char r[16];
    while (IS_DIGIT(ch) || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
           (ch && ch < 128 && strchr("-;/?:@&=+$,_.!~*'()[]%", (int)ch))) {
        if (ch == '%') {
            sb_cps(p, &b, p->buf + p->ptr, length);
            fwd(p, length);
            length = 0;
            scan_uri_escapes(p, name, sm, &b);
        } else {
            length++;
        }
        ch = PEEK(length);
    }
    if (length) {
        sb_cps(p, &b, p->buf + p->ptr, length);
        fwd(p, length);
    }
    if (!b.n) {
        wmark m = cur_mark(p);
        crepr(ch, r);
        fail(p, name, sm, &m, "expected URI, but found %s", r);
    }
    return sb_take(p, &b, &dummy);
}

static char *scan_tag_handle(P *p, const char *name, const wmark *sm)
{
    ucs ch = PEEK(0);
    size_t length;
    sbuf b = {0, 0, 0};
    char r[16];
    if (ch != '!') {
        wmark m = cur_mark(p);
        crepr(ch, r);
        fail(p, name, sm, &m, "expected '!', but found %s", r);
    }
    length = 1;
    ch = PEEK(length);
    if (ch != ' ') {
        while (IS_WORD(ch)) { length++; ch = PEEK(length); }
        if (ch != '!') {
            wmark m;
            fwd(p, length);
            m = cur_mark(p);
            crepr(ch, r);
            fail(p, name, sm, &m, "expected '!', but found %s", r);
        }
        length++;
    }
    sb_cps(p, &b, p->buf + p->ptr, length);
    fwd(p, length);
    return sb_take(p, &b, &length);
}

static void scan_directive_ignored_line(P *p, const wmark *sm)
{
    ucs ch;
    char r[16];
    while (PEEK(0) == ' ') fwd(p, 1);
    if (PEEK(0) == '#') while (!IS_BREAKZ(PEEK(0))) fwd(p, 1);
    ch = PEEK(0);
    if (!IS_BREAKZ(ch)) {
        wmark m = cur_mark(p);
        crepr(ch, r);
        fail(p, "while scanning a directive", sm, &m, "expected a comment or a line break, but found %s", r);
    }
    scan_line_break(p);
}

static void scan_directive(P *p)
{
    wmark sm = cur_mark(p), em;
    size_t nlen;
    char *name;
    tok *t;
    char r[16];
    long major = 0, minor = 0;
    char *handle = NULL, *prefix = NULL;
    fwd(p, 1);
    name = scan_directive_name(p, &sm, &nlen);
    if (strcmp(name, "YAML") == 0) {
        while (PEEK(0) == ' ') fwd(p, 1);
        major = scan_yaml_directive_number(p, &sm);
        if (PEEK(0) != '.') {
            wmark m = cur_mark(p);
            crepr(PEEK(0), r);
            fail(p, "while scanning a directive", &sm, &m, "expected a digit or '.', but found %s", r);
        }
        fwd(p, 1);
        minor = scan_yaml_directive_number(p, &sm);
        if (!IS_SPACEZ(PEEK(0))) {
            wmark m = cur_mark(p);
            crepr(PEEK(0), r);
            fail(p, "while scanning a directive", &sm, &m, "expected a digit or ' ', but found %s", r);
        }
        em = cur_mark(p);
    } else if (strcmp(name, "TAG") == 0) {
        while (PEEK(0) == ' ') fwd(p, 1);
        handle = scan_tag_handle(p, "while scanning a directive", &sm);
        if (PEEK(0) != ' ') {
            wmark m = cur_mark(p);
            crepr(PEEK(0), r);
            fail(p, "while scanning a directive", &sm, &m, "expected ' ', but found %s", r);
        }
        while (PEEK(0) == ' ') fwd(p, 1);
        prefix = scan_tag_uri(p, "while scanning a directive", &sm);
        if (!IS_SPACEZ(PEEK(0))) {
            wmark m = cur_mark(p);
            crepr(PEEK(0), r);
            fail(p, "while scanning a directive", &sm, &m, "expected ' ', but found %s", r);
        }
        em = cur_mark(p);
    } else {
        em = cur_mark(p);
        while (!IS_BREAKZ(PEEK(0))) fwd(p, 1);
    }
    scan_directive_ignored_line(p, &sm);
    t = tok_push(p, T_DIRECTIVE, sm, em);
    t->value = name; t->vlen = nlen;
    t->major = major; t->minor = minor;
    t->handle = handle; t->prefix = prefix;
}

/* ---- anchors, aliases, tags ---- */
static void scan_anchor(P *p, int type)
{
    wmark sm = cur_mark(p), em;
    const char *name = (PEEK(0) == '*') ? "while scanning an alias" : "while scanning an anchor";
    size_t length = 0;
    ucs ch;
    sbuf b = {0, 0, 0};
    tok *t;
    char r[16];
    fwd(p, 1);
    ch = PEEK(length);
    while (IS_WORD(ch)) { length++; ch = PEEK(length); }
    if (!length) {
        wmark m = cur_mark(p);
        crepr(ch, r);
        fail(p, name, &sm, &m, "expected alphabetic or numeric character, but found %s", r);
    }
    sb_cps(p, &b, p->buf + p->ptr, length);
    fwd(p, length);
    ch = PEEK(0);
    if (!(IS_BLANKZ(ch) || ch == '?' || ch == ':' || ch == ',' || ch == ']' || ch == '}' ||
          ch == '%' || ch == '@' || ch == '`')) {
        wmark m = cur_mark(p);
        crepr(ch, r);
        fail(p, name, &sm, &m, "expected alphabetic or numeric character, but found %s", r);
    }
    em = cur_mark(p);
    t = tok_push(p, type, sm, em);
    t->value = sb_take(p, &b, &t->vlen);
}

static void scan_tag(P *p)
{
    wmark sm = cur_mark(p), em;
    ucs ch = PEEK(1);
    char *handle = NULL, *suffix;
    tok *t;
    char r[16];
    if (ch == '<') {
        fwd(p, 2);
        suffix = scan_tag_uri(p, "while parsing a tag", &sm);
        if (PEEK(0) != '>') {
            wmark m = cur_mark(p);
            crepr(PEEK(0), r);
            fail(p, "while parsing a tag", &sm, &m, "expected '>', but found %s", r);
        }
        fwd(p, 1);
    } else if (IS_BLANKZ(ch)) {
        suffix = (char *)p_alloc(p, 2);
        suffix[0] = '!'; suffix[1] = 0;
        fwd(p, 1);
    } else {
        size_t length = 1;
        int use_handle = 0;
        while (!IS_SPACEZ(ch)) {
            if (ch == '!') { use_handle = 1; break; }
            length++;
            ch = PEEK(length);
        }
        if (use_handle) {
            handle = scan_tag_handle(p, "while scanning a tag", &sm);
        } else {
            handle = (char *)p_alloc(p, 2);
            handle[0] = '!'; handle[1] = 0;
            fwd(p, 1);
        }
        suffix = scan_tag_uri(p, "while scanning a tag", &sm);
    }
    ch = PEEK(0);
    if (!IS_SPACEZ(ch)) {
        wmark m = cur_mark(p);
        crepr(ch, r);
        fail(p, "while scanning a tag", &sm, &m, "expected ' ', but found %s", r);
    }
    em = cur_mark(p);
    t = tok_push(p, T_TAG, sm, em);
    t->handle = handle;
    t->value = suffix;
    t->vlen = strlen(suffix);
}

/* ---- block scalars ---- */
static void scan_block_scalar_breaks(P *p, long indent, sbuf *breaks, wmark *em)
{
    *em = cur_mark(p);
    while (p->col < indent && PEEK(0) == ' ') fwd(p, 1);
    while (IS_BREAK(PEEK(0))) {
        sb_cp(p, breaks, scan_line_break(p));
        *em = cur_mark(p);
        while (p->col < indent && PEEK(0) == ' ') fwd(p, 1);
    }
}

static void scan_block_scalar(P *p, int folded)
{
    sbuf chunks = {0, 0, 0}, breaks = {0, 0, 0};
    wmark sm = cur_mark(p), em;
    int chomping = 0; /* 0 None, -1 strip, +1 keep */
    long increment = 0, min_indent, indent;
    ucs ch, line_break = 0;
    tok *t;
    char r[16];

    fwd(p, 1);
    /* indicators */
    ch = PEEK(0);
    if (ch == '+' || ch == '-') {
        chomping = (ch == '+') ? 1 : -1;
        fwd(p, 1);
        ch = PEEK(0);
        if (IS_DIGIT(ch)) {
            increment = (long)(ch - '0');
            if (increment == 0) {
                wmark m = cur_mark(p);
                fail(p, "while scanning a block scalar", &sm, &m, "expected indentation indicator in the range 1-9, but found 0");
            }
            fwd(p, 1);
        }
    } else if (IS_DIGIT(ch)) {
        increment = (long)(ch - '0');
        if (increment == 0) {
            wmark m = cur_mark(p);
            fail(p, "while scanning a block scalar", &sm, &m, "expected indentation indicator in the range 1-9, but found 0");
        }
        fwd(p, 1);
        ch = PEEK(0);
        if (ch == '+' || ch == '-') {
            chomping = (ch == '+') ? 1 : -1;
            fwd(p, 1);
        }
    }
    ch = PEEK(0);
    if (!IS_SPACEZ(ch)) {
        wmark m = cur_mark(p);
        crepr(ch, r);
        fail(p, "while scanning a block scalar", &sm, &m, "expected chomping or indentation indicators, but found %s", r);
    }
    /* ignored line */
    while (PEEK(0) == ' ') fwd(p, 1);
    if (PEEK(0) == '#') while (!IS_BREAKZ(PEEK(0))) fwd(p, 1);
    ch = PEEK(0);
    if (!IS_BREAKZ(ch)) {
        wmark m = cur_mark(p);
        crepr(ch, r);
        fail(p, "while scanning a block scalar", &sm, &m, "expected a comment or a line break, but found %s", r);
    }
    scan_line_break(p);

    min_indent = p->indent + 1;
    if (min_indent < 1) min_indent = 1;
    if (!increment) {
        long max_indent = 0;
        em = cur_mark(p);
        while (PEEK(0) == ' ' || IS_BREAK(PEEK(0))) {
            if (PEEK(0) != ' ') {
                sb_cp(p, &breaks, scan_line_break(p));
                em = cur_mark(p);
            } else {
                fwd(p, 1);
                if (p->col > max_indent) max_indent = p->col;
            }
        }
        indent = max_indent > min_indent ? max_indent : min_indent;
    } else {
        indent = min_indent + increment - 1;
        scan_block_scalar_breaks(p, indent, &breaks, &em);
    }

    while (p->col == indent && PEEK(0) != 0) {
        int leading_non_space;
        size_t length = 0;
        sb_cat(p, &chunks, &breaks);
        leading_non_space = PEEK(0) != ' ' && PEEK(0) != '\t';
        while (!IS_BREAKZ(PEEK(length))) length++;
        sb_cps(p, &chunks, p->buf + p->ptr, length);
        fwd(p, length);
        line_break = scan_line_break(p);
        breaks.n = 0;
        scan_block_scalar_breaks(p, indent, &breaks, &em);
        if (p->col == indent && PEEK(0) != 0) {
            if (folded && line_break == '\n' && leading_non_space && PEEK(0) != ' ' && PEEK(0) != '\t') {
                if (!breaks.n) sb_cp(p, &chunks, ' ');
            } else if (line_break) {
                sb_cp(p, &chunks, line_break);
            }
        } else {
            break;
        }
    }
    if (chomping != -1 && line_break) sb_cp(p, &chunks, line_break);
    if (chomping == 1) sb_cat(p, &chunks, &breaks);
    p_free(p, breaks.d);
    t = tok_push(p, T_SCALAR, sm, em);
    t->value = sb_take(p, &chunks, &t->vlen);
    t->plain = 0;
    t->style = folded ? '>' : '|';
}

/* ---- flow scalars ---- */
static void scan_flow_scalar_breaks(P *p, const wmark *sm, sbuf *out)
{
    for (;;) {
        if (at_doc_separator(p)) {
            wmark m = cur_mark(p);
            fail(p, "while scanning a quoted scalar", sm, &m, "found unexpected document separator");
        }
        while (PEEK(0) == ' ' || PEEK(0) == '\t') fwd(p, 1);
        if (IS_BREAK(PEEK(0))) sb_cp(p, out, scan_line_break(p));
        else return;
    }
}

static void scan_flow_scalar_non_spaces(P *p, int dbl, const wmark *sm, sbuf *out)
{
    char r[16];
    for (;;) {
        size_t length = 0;
        ucs ch;
        for (;;) {
            ch = PEEK(length);
            if (ch == '\'' || ch == '"' || ch == '\\' || IS_BLANKZ(ch)) break;
            length++;
        }
        if (length) {
            sb_cps(p, out, p->buf + p->ptr, length);
            fwd(p, length);
        }
        ch = PEEK(0);
        if (!dbl && ch == '\'' && PEEK(1) == '\'') {
            sb_cp(p, out, '\'');
            fwd(p, 2);
        } else if ((dbl && ch == '\'') || (!dbl && (ch == '"' || ch == '\\'))) {
            sb_cp(p, out, ch);
            fwd(p, 1);
        } else if (dbl && ch == '\\') {
            ucs rep = 0;
            int have = 1;
            fwd(p, 1);
            ch = PEEK(0);
            switch (ch) {
            case '0': rep = 0; break;
            case 'a': rep = 7; break;
            case 'b': rep = 8; break;
            case 't': case '\t': rep = 9; break;
            case 'n': rep = 10; break;
            case 'v': rep = 11; break;
            case 'f': rep = 12; break;
            case 'r': rep = 13; break;
            case 'e': rep = 27; break;
            case ' ': rep = ' '; break;
            case '"': rep = '"'; break;
            case '\\': rep = '\\'; break;
            case '/': rep = '/'; break;
            case 'N': rep = 0x85; break;
            case '_': rep = 0xA0; break;
            case 'L': rep = 0x2028; break;
            case 'P': rep = 0x2029; break;
            default: have = 0;
            }
            if (have) {
                sb_cp(p, out, rep);
                fwd(p, 1);
            } else if (ch == 'x' || ch == 'u' || ch == 'U') {
                size_t len = ch == 'x' ? 2 : ch == 'u' ? 4 : 8, k;
                unsigned long code = 0;
                fwd(p, 1);
                for (k = 0; k < len; k++) {
                    if (!IS_HEX(PEEK(k))) {
                        wmark m = cur_mark(p);
                        crepr(PEEK(k), r);
                        fail(p, "while scanning a double-quoted scalar", sm, &m,
                             "expected escape sequence of %d hexadecimal numbers, but found %s", (int)len, r);
                    }
                    code = code * 16 + (unsigned long)hexval(PEEK(k));
                }
                if (code > 0x10FFFFUL) {
                    wmark m = cur_mark(p);
                    fail(p, "while scanning a double-quoted scalar", sm, &m, "escaped character out of range (0x%lx)", code);
                }
                sb_cp(p, out, (ucs)code);
                fwd(p, len);
            } else if (IS_BREAK(ch)) {
                scan_line_break(p);
                scan_flow_scalar_breaks(p, sm, out);
            } else {
                wmark m = cur_mark(p);
                crepr(ch, r);
                fail(p, "while scanning a double-quoted scalar", sm, &m, "found unknown escape character %s", r);
            }
        } else {
            return;
        }
    }
}

static void scan_flow_scalar_spaces(P *p, const wmark *sm, sbuf *out)
{
    size_t length = 0;
    ucs ch;
    size_t ws_start = p->ptr;
    while (PEEK(length) == ' ' || PEEK(length) == '\t') length++;
    fwd(p, length);
    ch = PEEK(0);
    if (ch == 0) {
        wmark m = cur_mark(p);
        fail(p, "while scanning a quoted scalar", sm, &m, "found unexpected end of stream");
    } else if (IS_BREAK(ch)) {
        sbuf brk = {0, 0, 0};
        ucs lb = scan_line_break(p);
        scan_flow_scalar_breaks(p, sm, &brk);
        if (lb != '\n') sb_cp(p, out, lb);
        else if (!brk.n) sb_cp(p, out, ' ');
        sb_cat(p, out, &brk);
        p_free(p, brk.d);
    } else {
        sb_cps(p, out, p->buf + ws_start, length);
    }
}

static void scan_flow_scalar(P *p, int dbl)
{
    sbuf chunks = {0, 0, 0};
    wmark sm = cur_mark(p), em;
    ucs quote = PEEK(0);
    tok *t;
    fwd(p, 1);
    scan_flow_scalar_non_spaces(p, dbl, &sm, &chunks);
    while (PEEK(0) != quote) {
        scan_flow_scalar_spaces(p, &sm, &chunks);
        scan_flow_scalar_non_spaces(p, dbl, &sm, &chunks);
    }
    fwd(p, 1);
    em = cur_mark(p);
    t = tok_push(p, T_SCALAR, sm, em);
    t->value = sb_take(p, &chunks, &t->vlen);
    t->plain = 0;
    t->style = dbl ? '"' : '\'';
}

/* ---- plain scalars ---- */
/* returns non-zero if `out` got something (PyYAML: truthy chunks list) */
static int scan_plain_spaces(P *p, sbuf *out)
{
    size_t length = 0;
    size_t ws_start = p->ptr;
    ucs ch;
    out->n = 0;
    if (out->d) out->d[0] = 0;
    while (PEEK(length) == ' ') length++;
    fwd(p, length);
    ch = PEEK(0);
    if (IS_BREAK(ch)) {
        sbuf brk = {0, 0, 0};
        ucs lb = scan_line_break(p);
        p->allow_simple_key = 1;
        if (at_doc_separator(p)) return 0;
        while (PEEK(0) == ' ' || IS_BREAK(PEEK(0))) {
            if (PEEK(0) == ' ') {
                fwd(p, 1);
            } else {
                sb_cp(p, &brk, scan_line_break(p));
                if (at_doc_separator(p)) { p_free(p, brk.d); out->n = 0; return 0; }
            }
        }
        if (lb != '\n') sb_cp(p, out, lb);
        else if (!brk.n) sb_cp(p, out, ' ');
        sb_cat(p, out, &brk);
        p_free(p, brk.d);
    } else if (length) {
        sb_cps(p, out, p->buf + ws_start, length);
    }
    return out->n != 0;
}

static void scan_plain(P *p)
{
    sbuf chunks = {0, 0, 0}, spaces = {0, 0, 0};
    wmark sm = cur_mark(p), em = sm;
    long indent = p->indent + 1;
    tok *t;
    for (;;) {
        size_t length = 0;
        if (PEEK(0) == '#') break;
        for (;;) {
            ucs ch = PEEK(length);
            if (IS_BLANKZ(ch)) break;
            if (ch == ':') {
                ucs nx = PEEK(length + 1);
                if (IS_BLANKZ(nx)) break;
                if (p->flow_level && (nx == ',' || nx == '[' || nx == ']' || nx == '{' || nx == '}')) break;
            }
            if (p->flow_level && (ch == ',' || ch == '?' || ch == '[' || ch == ']' || ch == '{' || ch == '}')) break;
            length++;
        }
        if (!length) break;
        p->allow_simple_key = 0;
        sb_cat(p, &chunks, &spaces);
        sb_cps(p, &chunks, p->buf + p->ptr, length);
        fwd(p, length);
        em = cur_mark(p);
        if (!scan_plain_spaces(p, &spaces) || PEEK(0) == '#' || (!p->flow_level && p->col < indent)) break;
    }
    p_free(p, spaces.d);
    t = tok_push(p, T_SCALAR, sm, em);
    t->value = sb_take(p, &chunks, &t->vlen);
    t->plain = 1;
    t->style = 0;
}

/* ---- fetchers ---- */
static void fetch_stream_end(P *p)
{
    wmark m;
    size_t i;
    unwind_indent(p, -1);
    remove_possible_simple_key(p);
    p->allow_simple_key = 0;
    for (i = 0; i < p->nsk; i++) p->sk[i].active = 0;
    m = cur_mark(p);
    tok_push(p, T_STREAM_END, m, m);
    p->done = 1;
}

static void fetch_document_indicator(P *p, int type)
{
    wmark s, e;
    unwind_indent(p, -1);
    remove_possible_simple_key(p);
    p->allow_simple_key = 0;
    s = cur_mark(p);
    fwd(p, 3);
    e = cur_mark(p);
    tok_push(p, type, s, e);
}

static void fetch_simple_indicator(P *p, int type)
{
    wmark s = cur_mark(p), e;
    fwd(p, 1);
    e = cur_mark(p);
    tok_push(p, type, s, e);
}

static void fetch_more_tokens(P *p)
{
    ucs ch;
    wmark m;
    char r[16];
    scan_to_next_token(p);
    stale_possible_simple_keys(p);
    unwind_indent(p, p->col);
    ch = PEEK(0);
    if (ch == 0) { fetch_stream_end(p); return; }
    if (ch == '%' && p->col == 0) {
        unwind_indent(p, -1);
        remove_possible_simple_key(p);
        p->allow_simple_key = 0;
        scan_directive(p);
        return;
    }
    if (ch == '-' && p->col == 0 && PEEK(1) == '-' && PEEK(2) == '-' && IS_BLANKZ(PEEK(3))) {
        fetch_document_indicator(p, T_DOC_START);
        return;
    }
    if (ch == '.' && p->col == 0 && PEEK(1) == '.' && PEEK(2) == '.' && IS_BLANKZ(PEEK(3))) {
        fetch_document_indicator(p, T_DOC_END);
        return;
    }
    if (ch == '[' || ch == '{') {
        save_possible_simple_key(p);
        if (p->flow_level >= MAX_DEPTH) {
            m = cur_mark(p);
            fail(p, NULL, NULL, &m, "maximum nesting depth exceeded");
        }
        p->flow_level++;
        sk_ensure(p, p->flow_level);
        p->allow_simple_key = 1;
        fetch_simple_indicator(p, ch == '[' ? T_FSEQ_START : T_FMAP_START);
        return;
    }
    if (ch == ']' || ch == '}') {
        remove_possible_simple_key(p);
        p->flow_level--;
        p->allow_simple_key = 0;
        fetch_simple_indicator(p, ch == ']' ? T_FSEQ_END : T_FMAP_END);
        if (p->flow_level < 0) {
            /* Unbalanced closing bracket: the parser is guaranteed to reject this
               token (PyYAML scans lazily and stops there too). */
            m = cur_mark(p);
            tok_push(p, T_STREAM_END, m, m);
            p->done = 1;
        }
        return;
    }
    if (ch == ',') {
        p->allow_simple_key = 1;
        remove_possible_simple_key(p);
        fetch_simple_indicator(p, T_FLOW_ENTRY);
        return;
    }
    if (ch == '-' && IS_BLANKZ(PEEK(1))) {
        if (!p->flow_level) {
            if (!p->allow_simple_key) {
                m = cur_mark(p);
                fail(p, NULL, NULL, &m, "sequence entries are not allowed here");
            }
            if (add_indent(p, p->col)) {
                m = cur_mark(p);
                tok_push(p, T_BSEQ_START, m, m);
            }
        }
        p->allow_simple_key = 1;
        remove_possible_simple_key(p);
        fetch_simple_indicator(p, T_BLOCK_ENTRY);
        return;
    }
    if (ch == '?' && (p->flow_level || IS_BLANKZ(PEEK(1)))) {
        if (!p->flow_level) {
            if (!p->allow_simple_key) {
                m = cur_mark(p);
                fail(p, NULL, NULL, &m, "mapping keys are not allowed here");
            }
            if (add_indent(p, p->col)) {
                m = cur_mark(p);
                tok_push(p, T_BMAP_START, m, m);
            }
        }
        p->allow_simple_key = !p->flow_level;
        remove_possible_simple_key(p);
        fetch_simple_indicator(p, T_KEY);
        return;
    }
    if (ch == ':' && (p->flow_level || IS_BLANKZ(PEEK(1)))) {
        skey *k;
        sk_ensure(p, p->flow_level);
        k = &p->sk[p->flow_level];
        if (k->active) {
            k->active = 0;
            tok_insert(p, k->token_number, T_KEY, k->mark, k->mark);
            if (!p->flow_level) {
                if (add_indent(p, k->column))
                    tok_insert(p, k->token_number, T_BMAP_START, k->mark, k->mark);
            }
            p->allow_simple_key = 0;
        } else {
            if (!p->flow_level) {
                if (!p->allow_simple_key) {
                    m = cur_mark(p);
                    fail(p, NULL, NULL, &m, "mapping values are not allowed here");
                }
                if (add_indent(p, p->col)) {
                    m = cur_mark(p);
                    tok_push(p, T_BMAP_START, m, m);
                }
            }
            p->allow_simple_key = !p->flow_level;
            remove_possible_simple_key(p);
        }
        fetch_simple_indicator(p, T_VALUE);
        return;
    }
    if (ch == '*' || ch == '&') {
        save_possible_simple_key(p);
        p->allow_simple_key = 0;
        scan_anchor(p, ch == '*' ? T_ALIAS : T_ANCHOR);
        return;
    }
    if (ch == '!') {
        save_possible_simple_key(p);
        p->allow_simple_key = 0;
        scan_tag(p);
        return;
    }
    if ((ch == '|' || ch == '>') && !p->flow_level) {
        p->allow_simple_key = 1;
        remove_possible_simple_key(p);
        scan_block_scalar(p, ch == '>');
        return;
    }
    if (ch == '\'' || ch == '"') {
        save_possible_simple_key(p);
        p->allow_simple_key = 0;
        scan_flow_scalar(p, ch == '"');
        return;
    }
    /* check_plain */
    if (!(IS_BLANKZ(ch) || (ch < 128 && strchr("-?:,[]{}#&*!|>'\"%@`", (int)ch))) ||
        (!IS_BLANKZ(PEEK(1)) && (ch == '-' || (!p->flow_level && (ch == '?' || ch == ':'))))) {
        save_possible_simple_key(p);
        p->allow_simple_key = 0;
        scan_plain(p);
        return;
    }
    m = cur_mark(p);
    crepr(ch, r);
    fail(p, "while scanning for the next token", NULL, &m, "found character %s that cannot start any token", r);
}

static void scan_all(P *p)
{
    wmark m = cur_mark(p);
    p->indent = -1;
    p->allow_simple_key = 1;
    sk_ensure(p, 0);
    tok_push(p, T_STREAM_START, m, m);
    while (!p->done) fetch_more_tokens(p);
}

/* ====================================================================== */
/* Resolver (YAML 1.1 implicit tags, like PyYAML resolver.py)             */
/* ====================================================================== */

static int is_one_of(const char *s, size_t n, const char *const *list)
{
    for (; *list; list++)
        if (strlen(*list) == n && memcmp(*list, s, n) == 0) return 1;
    return 0;
}

static int m_bool(const char *s, size_t n)
{
    static const char *const l[] = {"yes", "Yes", "YES", "no", "No", "NO", "true", "True", "TRUE",
                                    "false", "False", "FALSE", "on", "On", "ON", "off", "Off", "OFF", NULL};
    return is_one_of(s, n, l);
}

static int m_null(const char *s, size_t n)
{
    static const char *const l[] = {"~", "null", "Null", "NULL", NULL};
    return n == 0 || is_one_of(s, n, l);
}

#define DG(c) ((c) >= '0' && (c) <= '9')
#define DGU(c) (DG(c) || (c) == '_')

/* (:[0-5]?[0-9])+ starting at *j; returns 1 if at least one group matched */
static int m_sexa_groups(const char *s, size_t n, size_t *j)
{
    size_t i = *j;
    int groups = 0;
    while (i < n && s[i] == ':') {
        i++;
        if (i + 1 < n && s[i] >= '0' && s[i] <= '5' && DG(s[i + 1])) i += 2;
        else if (i < n && DG(s[i])) i += 1;
        else return 0;
        groups++;
    }
    *j = i;
    return groups > 0;
}

/* optional ([eE][-+][0-9]+) followed by end */
static int m_exp_end(const char *s, size_t n, size_t i)
{
    if (i == n) return 1;
    if (s[i] != 'e' && s[i] != 'E') return 0;
    i++;
    if (i >= n || (s[i] != '-' && s[i] != '+')) return 0;
    i++;
    if (i >= n) return 0;
    while (i < n && DG(s[i])) i++;
    return i == n;
}

static int m_float(const char *s, size_t n)
{
    size_t i = 0, j;
    if (n == 0) return 0;
    /* \.(nan|NaN|NAN) and \.[0-9][0-9_]*(exp)? */
    if (s[0] == '.') {
        static const char *const l[] = {".nan", ".NaN", ".NAN", ".inf", ".Inf", ".INF", NULL};
        if (is_one_of(s, n, l)) return 1;
        if (n >= 2 && DG(s[1])) {
            j = 2;
            while (j < n && DGU(s[j])) j++;
            return m_exp_end(s, n, j);
        }
        return 0;
    }
    if (s[0] == '-' || s[0] == '+') i = 1;
    if (i < n && s[i] == '.') {
        static const char *const l[] = {".inf", ".Inf", ".INF", NULL};
        return is_one_of(s + i, n - i, l);
    }
    if (i >= n || !DG(s[i])) return 0;
    j = i + 1;
    while (j < n && DGU(s[j])) j++;
    if (j < n && s[j] == '.') {
        j++;
        while (j < n && DGU(s[j])) j++;
        return m_exp_end(s, n, j);
    }
    if (j < n && s[j] == ':') {
        if (!m_sexa_groups(s, n, &j)) return 0;
        if (j >= n || s[j] != '.') return 0;
        j++;
        while (j < n && DGU(s[j])) j++;
        return j == n;
    }
    return 0;
}

static int m_int(const char *s, size_t n)
{
    size_t i = 0, j;
    if (n == 0) return 0;
    if (s[0] == '-' || s[0] == '+') i = 1;
    if (i >= n) return 0;
    if (s[i] == '0') {
        if (i + 1 == n) return 1;
        if (s[i + 1] == 'b') {
            if (i + 2 >= n) return 0;
            for (j = i + 2; j < n; j++) if (s[j] != '0' && s[j] != '1' && s[j] != '_') return 0;
            return 1;
        }
        if (s[i + 1] == 'x') {
            if (i + 2 >= n) return 0;
            for (j = i + 2; j < n; j++)
                if (!(DGU(s[j]) || (s[j] >= 'a' && s[j] <= 'f') || (s[j] >= 'A' && s[j] <= 'F'))) return 0;
            return 1;
        }
        for (j = i + 1; j < n; j++) if (!((s[j] >= '0' && s[j] <= '7') || s[j] == '_')) return 0;
        return 1;
    }
    if (s[i] < '1' || s[i] > '9') return 0;
    j = i + 1;
    while (j < n && DGU(s[j])) j++;
    if (j == n) return 1;
    if (s[j] != ':') return 0;
    if (!m_sexa_groups(s, n, &j)) return 0;
    return j == n;
}

static int m_timestamp(const char *s, size_t n)
{
    size_t i;
    if (n < 8) return 0;
    if (!(DG(s[0]) && DG(s[1]) && DG(s[2]) && DG(s[3]) && s[4] == '-')) return 0;
    if (n == 10 && DG(s[5]) && DG(s[6]) && s[7] == '-' && DG(s[8]) && DG(s[9])) return 1;
    i = 5;
#define D12() do { if (i < n && DG(s[i])) { i++; if (i < n && DG(s[i])) i++; } else return 0; } while (0)
#define D2() do { if (i + 1 < n && DG(s[i]) && DG(s[i + 1])) i += 2; else return 0; } while (0)
#define CH(c) do { if (i < n && s[i] == (c)) i++; else return 0; } while (0)
    D12(); CH('-'); D12();
    if (i < n && (s[i] == 'T' || s[i] == 't')) i++;
    else if (i < n && (s[i] == ' ' || s[i] == '\t')) { while (i < n && (s[i] == ' ' || s[i] == '\t')) i++; }
    else return 0;
    D12(); CH(':'); D2(); CH(':'); D2();
    if (i < n && s[i] == '.') { i++; while (i < n && DG(s[i])) i++; }
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i == n) return 1;
    if (s[i] == 'Z') return i + 1 == n;
    if (s[i] != '-' && s[i] != '+') return 0;
    i++;
    D12();
    if (i == n) return 1;
    CH(':'); D2();
    return i == n;
#undef D12
#undef D2
#undef CH
}

/* Tag a plain scalar would resolve to (resolver.py order). */
static int resolve_plain(const char *s, size_t n)
{
    if (m_bool(s, n)) return TG_BOOL;
    if (m_float(s, n)) return TG_FLOAT;
    if (m_int(s, n)) return TG_INT;
    if (n == 2 && s[0] == '<' && s[1] == '<') return TG_MERGE;
    if (m_null(s, n)) return TG_NULL;
    if (m_timestamp(s, n)) return TG_TIMESTAMP;
    if (n == 1 && s[0] == '=') return TG_VALUE;
    if (n == 1 && (s[0] == '!' || s[0] == '&' || s[0] == '*')) return TG_YAML;
    return TG_STR;
}

/* ====================================================================== */
/* Parser + composer (parser.py / composer.py)                             */
/* ====================================================================== */

#define TAG_NONE (-1)
#define TAG_NONSPECIFIC (-2)

static tok *pk(P *p) { return &p->toks[p->ti]; }
static tok *gt(P *p)
{
    tok *t = &p->toks[p->ti];
    if (p->ti + 1 < p->ntok) p->ti++;
    return t;
}
static int ck(P *p, int ty) { return p->toks[p->ti].type == ty; }

static inode *new_inode(P *p, int kind, wmark start)
{
    inode *n = (inode *)p_alloc(p, sizeof(inode));
    memset(n, 0, sizeof(*n));
    n->kind = kind;
    n->start = start;
    n->value = "";
    p->ninodes++;
    return n;
}

static void inode_add(P *p, inode *n, inode *kid)
{
    n->kids = (inode **)p_grow(p, n->kids, &n->cap, n->n + 1, sizeof(inode *));
    n->kids[n->n++] = kid;
}

static void inode_pair(P *p, inode *n, inode *k, inode *v)
{
    inode_add(p, n, k);
    inode_add(p, n, v);
}

static inode *empty_scalar(P *p, wmark m)
{
    inode *n = new_inode(p, K_SCALAR, m);
    n->tag = TG_NULL;
    return n;
}

/* classify a full tag string */
static int classify_tag(const char *tag)
{
    static const char pfx[] = "tag:yaml.org,2002:";
    size_t i;
    if (!tag) return TAG_NONE;
    if (strcmp(tag, "!") == 0) return TAG_NONSPECIFIC;
    if (strncmp(tag, pfx, sizeof(pfx) - 1) == 0) {
        const char *sfx = tag + sizeof(pfx) - 1;
        for (i = 0; i < sizeof(tag_names) / sizeof(tag_names[0]); i++)
            if (strcmp(sfx, tag_names[i]) == 0) return (int)i;
    }
    return TAG_NONE; /* unknown tags are ignored */
}

static inode *parse_node(P *p, int block, int indentless);

static void register_anchor(P *p, const tok *anchor, inode *n)
{
    if (!anchor) return;
    p->anchors = (anchor_ent *)p_grow(p, p->anchors, &p->capanch, p->nanch + 1, sizeof(anchor_ent));
    p->anchors[p->nanch].name = anchor->value;
    p->anchors[p->nanch].len = anchor->vlen;
    p->anchors[p->nanch].node = n;
    p->nanch++;
}

static anchor_ent *find_anchor(P *p, const char *name, size_t len)
{
    size_t i;
    for (i = p->nanch; i-- > 0;)
        if (p->anchors[i].len == len && memcmp(p->anchors[i].name, name, len) == 0) return &p->anchors[i];
    return NULL;
}

static void parse_block_sequence(P *p, inode *seq)
{
    tok *t = gt(p);
    wmark mark = t->start;
    for (;;) {
        if (ck(p, T_BLOCK_ENTRY)) {
            t = gt(p);
            if (!ck(p, T_BLOCK_ENTRY) && !ck(p, T_BLOCK_END)) inode_add(p, seq, parse_node(p, 1, 0));
            else inode_add(p, seq, empty_scalar(p, t->end));
            continue;
        }
        if (!ck(p, T_BLOCK_END)) {
            t = pk(p);
            fail(p, "while parsing a block collection", &mark, &t->start, "expected <block end>, but found '%s'", tok_names[t->type]);
        }
        gt(p);
        return;
    }
}

static void parse_indentless_sequence(P *p, inode *seq)
{
    while (ck(p, T_BLOCK_ENTRY)) {
        tok *t = gt(p);
        if (!ck(p, T_BLOCK_ENTRY) && !ck(p, T_KEY) && !ck(p, T_VALUE) && !ck(p, T_BLOCK_END))
            inode_add(p, seq, parse_node(p, 1, 0));
        else
            inode_add(p, seq, empty_scalar(p, t->end));
    }
}

static void parse_block_mapping(P *p, inode *map)
{
    tok *t = gt(p);
    wmark mark = t->start;
    for (;;) {
        inode *k, *v;
        if (ck(p, T_KEY)) {
            t = gt(p);
            if (!ck(p, T_KEY) && !ck(p, T_VALUE) && !ck(p, T_BLOCK_END)) k = parse_node(p, 1, 1);
            else k = empty_scalar(p, t->end);
        } else {
            if (!ck(p, T_BLOCK_END)) {
                t = pk(p);
                fail(p, "while parsing a block mapping", &mark, &t->start, "expected <block end>, but found '%s'", tok_names[t->type]);
            }
            gt(p);
            return;
        }
        if (ck(p, T_VALUE)) {
            t = gt(p);
            if (!ck(p, T_KEY) && !ck(p, T_VALUE) && !ck(p, T_BLOCK_END)) v = parse_node(p, 1, 1);
            else v = empty_scalar(p, t->end);
        } else {
            v = empty_scalar(p, pk(p)->start);
        }
        inode_pair(p, map, k, v);
    }
}

static void parse_flow_sequence(P *p, inode *seq)
{
    tok *t = gt(p);
    wmark mark = t->start;
    int first = 1;
    for (;;) {
        if (!ck(p, T_FSEQ_END)) {
            if (!first) {
                if (ck(p, T_FLOW_ENTRY)) {
                    gt(p);
                } else {
                    t = pk(p);
                    fail(p, "while parsing a flow sequence", &mark, &t->start, "expected ',' or ']', but got '%s'", tok_names[t->type]);
                }
            }
            first = 0;
            if (ck(p, T_KEY)) {
                inode *m, *k, *v;
                t = gt(p);
                m = new_inode(p, K_MAP, t->start);
                m->tag = TG_MAP;
                if (!ck(p, T_VALUE) && !ck(p, T_FLOW_ENTRY) && !ck(p, T_FSEQ_END)) k = parse_node(p, 0, 0);
                else k = empty_scalar(p, t->end);
                if (ck(p, T_VALUE)) {
                    t = gt(p);
                    if (!ck(p, T_FLOW_ENTRY) && !ck(p, T_FSEQ_END)) v = parse_node(p, 0, 0);
                    else v = empty_scalar(p, t->end);
                } else {
                    v = empty_scalar(p, pk(p)->start);
                }
                inode_pair(p, m, k, v);
                inode_add(p, seq, m);
                continue;
            } else if (!ck(p, T_FSEQ_END)) {
                inode_add(p, seq, parse_node(p, 0, 0));
                continue;
            }
        }
        gt(p);
        return;
    }
}

static void parse_flow_mapping(P *p, inode *map)
{
    tok *t = gt(p);
    wmark mark = t->start;
    int first = 1;
    for (;;) {
        if (!ck(p, T_FMAP_END)) {
            if (!first) {
                if (ck(p, T_FLOW_ENTRY)) {
                    gt(p);
                } else {
                    t = pk(p);
                    fail(p, "while parsing a flow mapping", &mark, &t->start, "expected ',' or '}', but got '%s'", tok_names[t->type]);
                }
            }
            first = 0;
            if (ck(p, T_KEY)) {
                inode *k, *v;
                t = gt(p);
                if (!ck(p, T_VALUE) && !ck(p, T_FLOW_ENTRY) && !ck(p, T_FMAP_END)) k = parse_node(p, 0, 0);
                else k = empty_scalar(p, t->end);
                if (ck(p, T_VALUE)) {
                    t = gt(p);
                    if (!ck(p, T_FLOW_ENTRY) && !ck(p, T_FMAP_END)) v = parse_node(p, 0, 0);
                    else v = empty_scalar(p, t->end);
                } else {
                    v = empty_scalar(p, pk(p)->start);
                }
                inode_pair(p, map, k, v);
                continue;
            } else if (!ck(p, T_FMAP_END)) {
                inode *k = parse_node(p, 0, 0);
                inode_pair(p, map, k, empty_scalar(p, pk(p)->start));
                continue;
            }
        }
        gt(p);
        return;
    }
}

static inode *parse_node(P *p, int block, int indentless)
{
    tok *anchor = NULL, *tagt = NULL;
    wmark start;
    int have_start = 0;
    char *tag = NULL;
    int tc;
    inode *n;

    if (ck(p, T_ALIAS)) {
        tok *t = gt(p);
        anchor_ent *a = find_anchor(p, t->value, t->vlen);
        if (!a) fail(p, NULL, NULL, &t->start, "found undefined alias '%.200s'", t->value);
        return a->node;
    }
    if (ck(p, T_ANCHOR)) {
        anchor = gt(p);
        start = anchor->start; have_start = 1;
        if (ck(p, T_TAG)) tagt = gt(p);
    } else if (ck(p, T_TAG)) {
        tagt = gt(p);
        start = tagt->start; have_start = 1;
        if (ck(p, T_ANCHOR)) anchor = gt(p);
    }
    if (tagt) {
        if (tagt->handle) {
            size_t i, found = (size_t)-1;
            for (i = 0; i < p->nth; i++)
                if (strcmp(p->th[i].handle, tagt->handle) == 0) { found = i; break; }
            if (found == (size_t)-1)
                fail(p, "while parsing a node", &start, &tagt->start, "found undefined tag handle '%.200s'", tagt->handle);
            {
                size_t a = strlen(p->th[found].prefix), b = strlen(tagt->value);
                tag = (char *)p_alloc(p, a + b + 1);
                memcpy(tag, p->th[found].prefix, a);
                memcpy(tag + a, tagt->value, b + 1);
            }
        } else {
            tag = tagt->value;
        }
    }
    if (!have_start) start = pk(p)->start;
    if (anchor) {
        anchor_ent *a = find_anchor(p, anchor->value, anchor->vlen);
        if (a) {
            char ctx[300];
            snprintf(ctx, sizeof(ctx), "found duplicate anchor '%.200s'; first occurrence", anchor->value);
            fail(p, ctx, &a->node->start, &start, "second occurrence");
        }
    }
    tc = classify_tag(tag);

    if (indentless && ck(p, T_BLOCK_ENTRY)) {
        n = new_inode(p, K_SEQ, start);
        n->tag = tc >= 0 ? tc : TG_SEQ;
        register_anchor(p, anchor, n);
        if (++p->depth > MAX_DEPTH) fail(p, NULL, NULL, &start, "maximum nesting depth exceeded");
        parse_indentless_sequence(p, n);
        p->depth--;
        return n;
    }
    if (ck(p, T_SCALAR)) {
        tok *t = gt(p);
        n = new_inode(p, K_SCALAR, start);
        n->value = t->value;
        n->vlen = t->vlen;
        if (tc >= 0) n->tag = tc;
        else if (tc == TAG_NONSPECIFIC || t->plain) n->tag = resolve_plain(t->value, t->vlen);
        else n->tag = TG_STR;
        register_anchor(p, anchor, n);
        return n;
    }
    if (ck(p, T_FSEQ_START) || ck(p, T_FMAP_START) || (block && (ck(p, T_BSEQ_START) || ck(p, T_BMAP_START)))) {
        int ty = pk(p)->type;
        int isseq = (ty == T_FSEQ_START || ty == T_BSEQ_START);
        n = new_inode(p, isseq ? K_SEQ : K_MAP, start);
        n->tag = tc >= 0 ? tc : (isseq ? TG_SEQ : TG_MAP);
        register_anchor(p, anchor, n);
        if (++p->depth > MAX_DEPTH) fail(p, NULL, NULL, &start, "maximum nesting depth exceeded");
        if (ty == T_FSEQ_START) parse_flow_sequence(p, n);
        else if (ty == T_FMAP_START) parse_flow_mapping(p, n);
        else if (ty == T_BSEQ_START) parse_block_sequence(p, n);
        else parse_block_mapping(p, n);
        p->depth--;
        return n;
    }
    if (anchor || tagt) {
        n = new_inode(p, K_SCALAR, start);
        if (tc >= 0) n->tag = tc;
        else n->tag = TG_NULL; /* empty plain scalar */
        register_anchor(p, anchor, n);
        return n;
    }
    {
        tok *t = pk(p);
        fail(p, block ? "while parsing a block node" : "while parsing a flow node", &start, &t->start,
             "expected the node content, but found '%s'", tok_names[t->type]);
    }
    return NULL;
}

static void set_default_tag_handles(P *p)
{
    p->nth = 0;
    p->th = (taghandle *)p_grow(p, p->th, &p->capth, 2, sizeof(taghandle));
    p->th[0].handle = (char *)"!";
    p->th[0].prefix = (char *)"!";
    p->th[1].handle = (char *)"!!";
    p->th[1].prefix = (char *)"tag:yaml.org,2002:";
    p->nth = 2;
}

static void process_directives(P *p)
{
    int have_version = 0;
    size_t i;
    int have_bang = 0, have_bangbang = 0;
    p->nth = 0;
    while (ck(p, T_DIRECTIVE)) {
        tok *t = gt(p);
        if (strcmp(t->value, "YAML") == 0) {
            if (have_version) fail(p, NULL, NULL, &t->start, "found duplicate YAML directive");
            if (t->major != 1) fail(p, NULL, NULL, &t->start, "found incompatible YAML document (version 1.* is required)");
            have_version = 1;
        } else if (strcmp(t->value, "TAG") == 0) {
            for (i = 0; i < p->nth; i++)
                if (strcmp(p->th[i].handle, t->handle) == 0)
                    fail(p, NULL, NULL, &t->start, "duplicate tag handle '%.200s'", t->handle);
            p->th = (taghandle *)p_grow(p, p->th, &p->capth, p->nth + 1, sizeof(taghandle));
            p->th[p->nth].handle = t->handle;
            p->th[p->nth].prefix = t->prefix;
            p->nth++;
        }
    }
    for (i = 0; i < p->nth; i++) {
        if (strcmp(p->th[i].handle, "!") == 0) have_bang = 1;
        if (strcmp(p->th[i].handle, "!!") == 0) have_bangbang = 1;
    }
    p->th = (taghandle *)p_grow(p, p->th, &p->capth, p->nth + 2, sizeof(taghandle));
    if (!have_bang) { p->th[p->nth].handle = (char *)"!"; p->th[p->nth].prefix = (char *)"!"; p->nth++; }
    if (!have_bangbang) { p->th[p->nth].handle = (char *)"!!"; p->th[p->nth].prefix = (char *)"tag:yaml.org,2002:"; p->nth++; }
}

static void add_doc(P *p, inode *n)
{
    p->docs = (inode **)p_grow(p, p->docs, &p->capdocs, p->ndocs + 1, sizeof(inode *));
    p->docs[p->ndocs++] = n;
}

/* parse_document_start: returns 0 at stream end, else 1 (after consuming '---') */
static int parse_document_start(P *p, wmark *docstart)
{
    while (ck(p, T_DOC_END)) gt(p);
    if (ck(p, T_STREAM_END)) return 0;
    *docstart = pk(p)->start;
    process_directives(p);
    if (!ck(p, T_DOC_START)) {
        tok *t = pk(p);
        fail(p, NULL, NULL, &t->start, "expected '<document start>', but found '%s'", tok_names[t->type]);
    }
    gt(p);
    return 1;
}

static void parse_stream(P *p, int all_docs)
{
    wmark ds;
    inode *n;
    gt(p); /* STREAM-START */
    if (!ck(p, T_DIRECTIVE) && !ck(p, T_DOC_START) && !ck(p, T_STREAM_END)) {
        set_default_tag_handles(p);
        p->nanch = 0;
        n = parse_node(p, 1, 0);
        if (ck(p, T_DOC_END)) gt(p);
        add_doc(p, n);
    }
    for (;;) {
        if (!parse_document_start(p, &ds)) break;
        if (!all_docs && p->ndocs > 0)
            fail(p, "expected a single document in the stream", &p->docs[0]->start, &ds, "but found another document");
        p->nanch = 0;
        if (ck(p, T_DIRECTIVE) || ck(p, T_DOC_START) || ck(p, T_DOC_END) || ck(p, T_STREAM_END))
            n = empty_scalar(p, pk(p)->start);
        else
            n = parse_node(p, 1, 0);
        if (ck(p, T_DOC_END)) gt(p);
        add_doc(p, n);
    }
}

/* ====================================================================== */
/* Constructor (constructor.py SafeConstructor)                            */
/* ====================================================================== */

static const char *kind_name(int k)
{
    return k == K_SCALAR ? "scalar" : k == K_SEQ ? "sequence" : "mapping";
}

static wy_node *fnew(P *p, wy_type t, const inode *src)
{
    wy_node *n;
    if (p->budget == 0) {
        wmark m = src ? src->start : cur_mark(p);
        fail(p, NULL, NULL, &m, "document too large (alias expansion limit exceeded)");
    }
    p->budget--;
    p->reg = (wy_node **)p_grow(p, p->reg, &p->capreg, p->nreg + 1, sizeof(wy_node *));
    n = (wy_node *)calloc(1, sizeof(wy_node));
    if (!n) p_oom(p);
    n->type = t;
    p->reg[p->nreg++] = n;
    return n;
}

/* Item arrays have capacity max(4, next power of two >= n); grows them if full.
   Returns 0 on out-of-memory (arrays unchanged). */
static int wy_grow_(wy_node *c)
{
    size_t cap;
    wy_node **ni;
    if (!(c->n == 0 || (c->n >= 4 && (c->n & (c->n - 1)) == 0))) return 1;
    cap = c->n ? c->n * 2 : 4;
    if (cap > ((size_t)-1) / sizeof(wy_node *)) return 0;
    ni = (wy_node **)realloc(c->items, cap * sizeof(wy_node *));
    if (!ni) return 0;
    c->items = ni;
    if (c->type == WY_MAP) {
        ni = (wy_node **)realloc(c->keys, cap * sizeof(wy_node *));
        if (!ni) return 0;
        c->keys = ni;
    }
    return 1;
}

static void fpush_raw(P *p, wy_node *c, wy_node *k, wy_node *v)
{
    if (!wy_grow_(c)) p_oom(p);
    c->items[c->n] = v;
    if (c->type == WY_MAP) c->keys[c->n] = k;
    c->n++;
}

static void orphan(P *p, wy_node *n)
{
    p->orph = (wy_node **)p_grow(p, p->orph, &p->caporph, p->norph + 1, sizeof(wy_node *));
    p->orph[p->norph++] = n;
}

static void need_kind(P *p, const inode *n, int kind)
{
    if (n->kind != kind)
        fail(p, NULL, NULL, &n->start, "expected a %s node, but found %s", kind_name(kind), kind_name(n->kind));
}

static wy_node *construct(P *p, inode *n);

static wy_node *mk_str(P *p, const inode *src, const char *s, size_t len)
{
    wy_node *r = fnew(p, WY_STR, src);
    r->s = wy_strndup_(s, len);
    if (!r->s) p_oom(p);
    r->slen = len;
    return r;
}

/* digits in base; returns 1 ok, sets *ovf and *dv on overflow */
static int parse_digits(const char *s, size_t n, int base, unsigned long long *uv, int *ovf, double *dv)
{
    size_t i;
    unsigned long long v = 0;
    double d = 0.0;
    *ovf = 0;
    if (n == 0) return 0;
    for (i = 0; i < n; i++) {
        int c = (unsigned char)s[i], dg;
        if (c >= '0' && c <= '9') dg = c - '0';
        else if (c >= 'a' && c <= 'z') dg = c - 'a' + 10;
        else if (c >= 'A' && c <= 'Z') dg = c - 'A' + 10;
        else return 0;
        if (dg >= base) return 0;
        d = d * base + dg;
        if (!*ovf) {
            if (v > (ULLONG_MAX - (unsigned)dg) / (unsigned)base) *ovf = 1;
            else v = v * (unsigned)base + (unsigned)dg;
        }
    }
    *uv = v;
    *dv = d;
    return 1;
}

static wy_node *int_result(P *p, const inode *src, int sign, unsigned long long v, int ovf, double d)
{
    wy_node *r;
    if (!ovf) {
        if (sign > 0 && v <= (unsigned long long)LLONG_MAX) {
            r = fnew(p, WY_INT, src);
            r->i = (long long)v;
            return r;
        }
        if (sign < 0 && v <= (unsigned long long)LLONG_MAX + 1ULL) {
            r = fnew(p, WY_INT, src);
            r->i = v == (unsigned long long)LLONG_MAX + 1ULL ? LLONG_MIN : -(long long)v;
            return r;
        }
    }
    /* out of range for long long: approximate as float */
    r = fnew(p, WY_FLOAT, src);
    r->f = sign * (ovf ? d : (double)v);
    return r;
}

static wy_node *construct_int(P *p, inode *n)
{
    char *v = (char *)p_alloc(p, n->vlen + 1);
    size_t len = 0, i;
    int sign = 1, ovf = 0;
    unsigned long long uv = 0;
    double dv = 0.0;
    const char *s;
    for (i = 0; i < n->vlen; i++) if (n->value[i] != '_') v[len++] = n->value[i];
    v[len] = 0;
    s = v;
    if (len == 0) fail(p, NULL, NULL, &n->start, "invalid literal for int(): '%.200s'", n->value);
    if (s[0] == '-') sign = -1;
    if (s[0] == '-' || s[0] == '+') { s++; len--; }
    if (len == 1 && s[0] == '0') { uv = 0; }
    else if (len >= 2 && s[0] == '0' && s[1] == 'b') {
        if (!parse_digits(s + 2, len - 2, 2, &uv, &ovf, &dv)) goto bad;
    } else if (len >= 2 && s[0] == '0' && s[1] == 'x') {
        if (!parse_digits(s + 2, len - 2, 16, &uv, &ovf, &dv)) goto bad;
    } else if (len >= 1 && s[0] == '0') {
        const char *q = s;
        size_t ql = len;
        if (ql >= 2 && (q[1] == 'o' || q[1] == 'O')) { q += 2; ql -= 2; }
        if (!parse_digits(q, ql, 8, &uv, &ovf, &dv)) goto bad;
    } else if (memchr(s, ':', len)) {
        /* sexagesimal */
        size_t a = 0;
        double dtot = 0.0;
        unsigned long long tot = 0;
        while (a <= len) {
            size_t b = a;
            unsigned long long pv;
            int povf;
            double pd;
            while (b < len && s[b] != ':') b++;
            if (!parse_digits(s + a, b - a, 10, &pv, &povf, &pd)) goto bad;
            dtot = dtot * 60.0 + pd;
            if (!ovf) {
                if (povf || tot > (ULLONG_MAX - pv) / 60ULL) ovf = 1;
                else tot = tot * 60ULL + pv;
            }
            a = b + 1;
        }
        uv = tot;
        dv = dtot;
    } else {
        if (!parse_digits(s, len, 10, &uv, &ovf, &dv)) goto bad;
        if (ovf) {
            int ok;
            dv = c_strtod(s, len, &ok);
        }
    }
    p_free(p, v);
    return int_result(p, n, sign, uv, ovf, dv);
bad:
    fail(p, NULL, NULL, &n->start, "invalid literal for int(): '%.200s'", n->value);
    return NULL;
}

static double nan_value(void)
{
#ifdef NAN
    return (double)NAN;
#else
    double z = 0.0;
    return z / z;
#endif
}

static int py_float(const char *s, size_t len, double *out)
{
    int ok;
    size_t i;
    if (len == 0) return 0;
    for (i = 0; i < len; i++) {
        char c = s[i];
        if (c == 'x' || c == 'X' || c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') return 0;
    }
    *out = c_strtod(s, len, &ok);
    return ok;
}

static wy_node *construct_float(P *p, inode *n)
{
    char *v = (char *)p_alloc(p, n->vlen + 1);
    size_t len = 0, i;
    int sign = 1;
    const char *s;
    double d = 0.0;
    wy_node *r;
    for (i = 0; i < n->vlen; i++) {
        char c = n->value[i];
        if (c == '_') continue;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        v[len++] = c;
    }
    v[len] = 0;
    s = v;
    if (len == 0) goto bad;
    if (s[0] == '-') sign = -1;
    if (s[0] == '-' || s[0] == '+') { s++; len--; }
    if (len == 4 && memcmp(s, ".inf", 4) == 0) d = sign * HUGE_VAL;
    else if (len == 4 && memcmp(s, ".nan", 4) == 0) d = nan_value();
    else if (memchr(s, ':', len)) {
        size_t a = 0;
        double tot = 0.0;
        while (a <= len) {
            size_t b = a;
            double pd;
            while (b < len && s[b] != ':') b++;
            if (!py_float(s + a, b - a, &pd)) goto bad;
            tot = tot * 60.0 + pd;
            a = b + 1;
        }
        d = sign * tot;
    } else {
        if (!py_float(s, len, &d)) goto bad;
        d = sign * d;
    }
    p_free(p, v);
    r = fnew(p, WY_FLOAT, n);
    r->f = d;
    return r;
bad:
    fail(p, NULL, NULL, &n->start, "could not convert string to float: '%.200s'", n->value);
    return NULL;
}

static wy_node *construct_bool(P *p, inode *n)
{
    char low[8];
    size_t i;
    wy_node *r;
    int b = -1;
    if (n->vlen < sizeof(low)) {
        for (i = 0; i < n->vlen; i++) {
            char c = n->value[i];
            low[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
        }
        low[n->vlen] = 0;
        if (!strcmp(low, "yes") || !strcmp(low, "true") || !strcmp(low, "on")) b = 1;
        else if (!strcmp(low, "no") || !strcmp(low, "false") || !strcmp(low, "off")) b = 0;
    }
    if (b < 0) fail(p, NULL, NULL, &n->start, "invalid boolean value '%.200s'", n->value);
    r = fnew(p, WY_BOOL, n);
    r->b = b;
    return r;
}

static int b64val(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static wy_node *construct_binary(P *p, inode *n)
{
    char *out = (char *)p_alloc(p, n->vlen / 4 * 3 + 4);
    size_t o = 0, i;
    unsigned long acc = 0;
    int bits = 0, q = 0;
    wy_node *r;
    for (i = 0; i < n->vlen; i++) {
        unsigned char c = (unsigned char)n->value[i];
        int v;
        if (c >= 0x80) fail(p, NULL, NULL, &n->start, "failed to convert base64 data into ascii");
        if (c == '=') break;
        v = b64val(c);
        if (v < 0) continue;
        acc = (acc << 6) | (unsigned long)v;
        bits += 6;
        q++;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (char)((acc >> bits) & 0xFF);
        }
    }
    if (q % 4 == 1) fail(p, NULL, NULL, &n->start, "failed to decode base64 data: Incorrect padding");
    r = mk_str(p, n, out, o);
    p_free(p, out);
    return r;
}

/* ---- mapping keys: Python dict semantics ---- */
static int knum(const wy_node *k)
{
    return k->type == WY_BOOL || k->type == WY_INT || k->type == WY_FLOAT;
}

static int ll_eq_double(long long i, double f)
{
    if (f != f) return 0;
    if (f != floor(f)) return 0;
    if (f < -9223372036854775808.0 || f >= 9223372036854775808.0) return 0;
    return (long long)f == i;
}

static int key_eq(const wy_node *a, const wy_node *b)
{
    if (knum(a) && knum(b)) {
        if (a->type == WY_FLOAT || b->type == WY_FLOAT) {
            if (a->type == WY_FLOAT && b->type == WY_FLOAT)
                return a->f == b->f || (a->f != a->f && b->f != b->f);
            if (a->type == WY_FLOAT) return ll_eq_double(b->type == WY_BOOL ? b->b : b->i, a->f);
            return ll_eq_double(a->type == WY_BOOL ? a->b : a->i, b->f);
        }
        return (a->type == WY_BOOL ? (long long)a->b : a->i) == (b->type == WY_BOOL ? (long long)b->b : b->i);
    }
    if (a->type != b->type) return 0;
    if (a->type == WY_NULL) return 1;
    if (a->type == WY_STR) return a->slen == b->slen && memcmp(a->s, b->s, a->slen) == 0;
    return a == b;
}

static size_t key_hash(const wy_node *k)
{
    size_t h = 1469598103U;
    if (knum(k)) {
        double f;
        if (k->type == WY_FLOAT) {
            f = k->f;
            if (f != f) return 7;
            if (f == floor(f) && f >= -9223372036854775808.0 && f < 9223372036854775808.0)
                return (size_t)(unsigned long long)(long long)f * 2654435761U;
            {
                unsigned char b[sizeof(double)];
                size_t i;
                if (f == 0.0) f = 0.0;
                memcpy(b, &f, sizeof(double));
                for (i = 0; i < sizeof(double); i++) h = (h ^ b[i]) * 16777619U;
                return h;
            }
        }
        return (size_t)(unsigned long long)(k->type == WY_BOOL ? (long long)k->b : k->i) * 2654435761U;
    }
    if (k->type == WY_STR) {
        size_t i;
        for (i = 0; i < k->slen; i++) h = (h ^ (unsigned char)k->s[i]) * 16777619U;
        return h;
    }
    return 3;
}

typedef struct { size_t *slots; size_t cap; } kindex;

static void kindex_rebuild(P *p, kindex *ix, const wy_node *m)
{
    size_t cap = 16, i;
    while (cap < m->n * 2 + 2) cap *= 2;
    p_free(p, ix->slots);
    ix->slots = (size_t *)p_alloc(p, cap * sizeof(size_t));
    memset(ix->slots, 0, cap * sizeof(size_t));
    ix->cap = cap;
    for (i = 0; i < m->n; i++) {
        size_t h = key_hash(m->keys[i]) & (cap - 1);
        while (ix->slots[h]) h = (h + 1) & (cap - 1);
        ix->slots[h] = i + 1;
    }
}

static size_t kfind(const kindex *ix, const wy_node *m, const wy_node *k)
{
    if (ix->slots) {
        size_t h = key_hash(k) & (ix->cap - 1);
        while (ix->slots[h]) {
            if (key_eq(m->keys[ix->slots[h] - 1], k)) return ix->slots[h] - 1;
            h = (h + 1) & (ix->cap - 1);
        }
        return (size_t)-1;
    } else {
        size_t i;
        for (i = 0; i < m->n; i++) if (key_eq(m->keys[i], k)) return i;
        return (size_t)-1;
    }
}

static void kadd(P *p, kindex *ix, wy_node *m, wy_node *k, wy_node *v)
{
    fpush_raw(p, m, k, v);
    if (m->n >= 12) {
        if (!ix->slots || m->n * 2 + 2 > ix->cap) kindex_rebuild(p, ix, m);
        else {
            size_t h = key_hash(k) & (ix->cap - 1);
            while (ix->slots[h]) h = (h + 1) & (ix->cap - 1);
            ix->slots[h] = m->n;
        }
    }
}

static void flatten_mapping(P *p, inode *node, int depth)
{
    inode **merge = NULL;
    size_t nmerge = 0, capmerge = 0, idx = 0;
    if (depth > MAX_DEPTH) fail(p, NULL, NULL, &node->start, "maximum merge depth exceeded");
    while (idx < node->n / 2) {
        inode *k = node->kids[2 * idx], *v = node->kids[2 * idx + 1];
        if (k->tag == TG_MERGE) {
            memmove(node->kids + 2 * idx, node->kids + 2 * idx + 2, (node->n - 2 * idx - 2) * sizeof(inode *));
            node->n -= 2;
            if (v->kind == K_MAP) {
                flatten_mapping(p, v, depth + 1);
                merge = (inode **)p_grow(p, merge, &capmerge, nmerge + v->n, sizeof(inode *));
                if (v->n) memcpy(merge + nmerge, v->kids, v->n * sizeof(inode *));
                nmerge += v->n;
            } else if (v->kind == K_SEQ) {
                size_t j;
                for (j = 0; j < v->n; j++) {
                    inode *sub = v->kids[j];
                    if (sub->kind != K_MAP)
                        fail(p, "while constructing a mapping", &node->start, &sub->start,
                             "expected a mapping for merging, but found %s", kind_name(sub->kind));
                    flatten_mapping(p, sub, depth + 1);
                }
                for (j = v->n; j-- > 0;) {
                    inode *sub = v->kids[j];
                    merge = (inode **)p_grow(p, merge, &capmerge, nmerge + sub->n, sizeof(inode *));
                    if (sub->n) memcpy(merge + nmerge, sub->kids, sub->n * sizeof(inode *));
                    nmerge += sub->n;
                }
            } else {
                fail(p, "while constructing a mapping", &node->start, &v->start,
                     "expected a mapping or list of mappings for merging, but found %s", kind_name(v->kind));
            }
        } else {
            if (k->tag == TG_VALUE) k->tag = TG_STR;
            idx++;
        }
    }
    if (nmerge) {
        size_t total = nmerge + node->n;
        inode **nk = (inode **)p_alloc(p, total * sizeof(inode *));
        memcpy(nk, merge, nmerge * sizeof(inode *));
        if (node->n) memcpy(nk + nmerge, node->kids, node->n * sizeof(inode *));
        p_free(p, node->kids);
        node->kids = nk;
        node->n = total;
        node->cap = total;
    }
    p_free(p, merge);
}

static wy_node *construct_mapping(P *p, inode *n, int as_set)
{
    wy_node *m;
    kindex ix = {NULL, 0};
    size_t i;
    need_kind(p, n, K_MAP);
    flatten_mapping(p, n, 0);
    m = fnew(p, WY_MAP, n);
    for (i = 0; i + 1 < n->n; i += 2) {
        inode *kn = n->kids[i], *vn = n->kids[i + 1];
        wy_node *k = construct(p, kn), *v;
        size_t at;
        if (k->type == WY_SEQ || k->type == WY_MAP)
            fail(p, "while constructing a mapping", &n->start, &kn->start, "found unhashable key");
        v = as_set ? fnew(p, WY_NULL, vn) : construct(p, vn);
        at = kfind(&ix, m, k);
        if (at != (size_t)-1) {
            orphan(p, m->items[at]);
            m->items[at] = v;
            orphan(p, k);
        } else {
            kadd(p, &ix, m, k, v);
        }
    }
    p_free(p, ix.slots);
    return m;
}

static wy_node *construct_pairs(P *p, inode *n, const char *what)
{
    wy_node *r;
    size_t i;
    if (n->kind != K_SEQ)
        fail(p, what, &n->start, &n->start, "expected a sequence, but found %s", kind_name(n->kind));
    r = fnew(p, WY_SEQ, n);
    for (i = 0; i < n->n; i++) {
        inode *sub = n->kids[i];
        wy_node *pair;
        if (sub->kind != K_MAP)
            fail(p, what, &n->start, &sub->start, "expected a mapping of length 1, but found %s", kind_name(sub->kind));
        if (sub->n != 2)
            fail(p, what, &n->start, &sub->start, "expected a single mapping item, but found %lu items", (unsigned long)(sub->n / 2));
        pair = fnew(p, WY_SEQ, sub);
        fpush_raw(p, r, NULL, pair);
        fpush_raw(p, pair, NULL, construct(p, sub->kids[0]));
        fpush_raw(p, pair, NULL, construct(p, sub->kids[1]));
    }
    return r;
}

static wy_node *construct(P *p, inode *n)
{
    wy_node *r;
    size_t i;
    if (++p->depth > MAX_DEPTH * 2) fail(p, NULL, NULL, &n->start, "maximum nesting depth exceeded");
    if (n->constructing)
        fail(p, NULL, NULL, &n->start, "found recursive structure (recursive aliases are not supported)");
    n->constructing = 1;
    switch (n->tag) {
    case TG_STR:
    case TG_TIMESTAMP:
        need_kind(p, n, K_SCALAR);
        r = mk_str(p, n, n->value, n->vlen);
        break;
    case TG_NULL:
        need_kind(p, n, K_SCALAR);
        r = fnew(p, WY_NULL, n);
        break;
    case TG_BOOL:
        need_kind(p, n, K_SCALAR);
        r = construct_bool(p, n);
        break;
    case TG_INT:
        need_kind(p, n, K_SCALAR);
        r = construct_int(p, n);
        break;
    case TG_FLOAT:
        need_kind(p, n, K_SCALAR);
        r = construct_float(p, n);
        break;
    case TG_BINARY:
        need_kind(p, n, K_SCALAR);
        r = construct_binary(p, n);
        break;
    case TG_SEQ:
        need_kind(p, n, K_SEQ);
        r = fnew(p, WY_SEQ, n);
        for (i = 0; i < n->n; i++) fpush_raw(p, r, NULL, construct(p, n->kids[i]));
        break;
    case TG_MAP:
        r = construct_mapping(p, n, 0);
        break;
    case TG_SET:
        r = construct_mapping(p, n, 1);
        break;
    case TG_OMAP:
        r = construct_pairs(p, n, "while constructing an ordered map");
        break;
    case TG_PAIRS:
        r = construct_pairs(p, n, "while constructing pairs");
        break;
    default:
        fail(p, NULL, NULL, &n->start, "could not determine a constructor for the tag 'tag:yaml.org,2002:%s'", tag_names[n->tag]);
        r = NULL;
    }
    n->constructing = 0;
    p->depth--;
    return r;
}

/* ====================================================================== */
/* Public: parse / free / builders                                         */
/* ====================================================================== */

static void wy_free_shallow(wy_node *n)
{
    free(n->s);
    free(n->items);
    free(n->keys);
    free(n);
}

void wy_free(wy_node *node)
{
    size_t i;
    if (!node) return;
    if (node->type == WY_SEQ || node->type == WY_MAP) {
        for (i = 0; i < node->n; i++) {
            if (node->items) wy_free(node->items[i]);
            if (node->keys) wy_free(node->keys[i]);
        }
    }
    wy_free_shallow(node);
}

static void parse_run(P *p, const char *text, size_t len, int all_docs)
{
    size_t i;
    wy_node *root = NULL;
    reader_init(p, text, len);
    scan_all(p);
    p->ti = 0;
    parse_stream(p, all_docs);
    p->budget = p->ninodes * 10 + 2000000;
    p->depth = 0;
    if (all_docs) {
        root = fnew(p, WY_SEQ, NULL);
        for (i = 0; i < p->ndocs; i++) fpush_raw(p, root, NULL, construct(p, p->docs[i]));
    } else if (p->ndocs) {
        root = construct(p, p->docs[0]);
    } else {
        root = fnew(p, WY_NULL, NULL);
    }
    /* success: the tree owns its nodes now; drop replaced duplicates */
    for (i = 0; i < p->norph; i++) wy_free(p->orph[i]);
    p->norph = 0;
    p->nreg = 0;
    p->result = root;
}

static int run_guarded(P *p, const char *text, size_t len, int all_docs)
{
    if (setjmp(p->jb) != 0) return 0;
    parse_run(p, text, len, all_docs);
    return 1;
}

wy_node *wy_parse(const char *text, size_t len, int all_docs, char **err)
{
    P *p;
    wy_node *res = NULL;
    if (err) *err = NULL;
    p = (P *)calloc(1, sizeof(P));
    if (!p) {
        if (err) *err = wy_strndup_("out of memory", 13);
        return NULL;
    }
    if (run_guarded(p, text ? text : "", len, all_docs)) {
        res = p->result;
    } else {
        size_t i;
        for (i = 0; i < p->nreg; i++) wy_free_shallow(p->reg[i]);
        p->nreg = 0;
        res = NULL;
        if (err) { *err = p->err; p->err = NULL; }
    }
    free(p->err);
    p_free_all(p);
    free(p);
    return res;
}

wy_node *wy_new(wy_type t)
{
    wy_node *n = (wy_node *)calloc(1, sizeof(wy_node));
    if (!n) return NULL;
    n->type = t;
    if (t == WY_STR) {
        n->s = (char *)malloc(1);
        if (!n->s) { free(n); return NULL; }
        n->s[0] = 0;
    }
    return n;
}

wy_node *wy_new_str(const char *s, size_t len)
{
    wy_node *n = (wy_node *)calloc(1, sizeof(wy_node));
    if (!n) return NULL;
    n->type = WY_STR;
    n->s = wy_strndup_(s ? s : "", s ? len : 0);
    if (!n->s) { free(n); return NULL; }
    n->slen = s ? len : 0;
    return n;
}

void wy_seq_push(wy_node *seq, wy_node *item)
{
    if (!seq || seq->type != WY_SEQ || !wy_grow_(seq)) { wy_free(item); return; }
    seq->items[seq->n++] = item;
}

void wy_map_put(wy_node *map, wy_node *key, wy_node *val)
{
    if (!map || map->type != WY_MAP || !wy_grow_(map)) { wy_free(key); wy_free(val); return; }
    map->keys[map->n] = key;
    map->items[map->n] = val;
    map->n++;
}

/* ====================================================================== */
/* Emitter (port of PyYAML emitter.py for block style + representer.py)    */
/* ====================================================================== */

#define IND_NONE LONG_MIN
#define BEST_INDENT 2
#define BEST_WIDTH 80

typedef struct {
    char *d; size_t n, cap; int oom;
    long column;
    int whitespace, indention, open_ended;
    long indent; long *indents; size_t nind, capind;
    int flow_level;
    int root_ctx, seq_ctx, map_ctx, sk_ctx;
} E;

typedef struct {
    ucs *t; size_t n;
    int implicit0, implicit1;
    int empty, multiline;
    int allow_flow_plain, allow_block_plain, allow_single_quoted, allow_double_quoted, allow_block;
} escalar;

static void e_raw(E *e, const char *s, size_t n)
{
    if (e->oom) return;
    if (e->n + n + 1 > e->cap) {
        size_t nc = e->cap ? e->cap : 256;
        char *nd;
        while (nc < e->n + n + 1) {
            if (nc > ((size_t)-1) / 2) { e->oom = 1; return; }
            nc *= 2;
        }
        nd = (char *)realloc(e->d, nc);
        if (!nd) { e->oom = 1; return; }
        e->d = nd;
        e->cap = nc;
    }
    memcpy(e->d + e->n, s, n);
    e->n += n;
    e->d[e->n] = 0;
}

/* write code points [a, b) and advance column */
static void e_cps(E *e, const ucs *t, size_t a, size_t b)
{
    char tmp[64];
    size_t k = 0, i;
    for (i = a; i < b; i++) {
        if (k > sizeof(tmp) - 5) { e_raw(e, tmp, k); k = 0; }
        k += (size_t)utf8_put(tmp + k, t[i]);
    }
    if (k) e_raw(e, tmp, k);
    e->column += (long)(b - a);
}

static void e_str(E *e, const char *s)
{
    size_t n = strlen(s);
    e_raw(e, s, n);
    e->column += (long)n;
}

static void write_indicator(E *e, const char *ind, int need_ws, int whitespace, int indention)
{
    if (!(e->whitespace || !need_ws)) e_str(e, " ");
    e_str(e, ind);
    e->whitespace = whitespace;
    e->indention = e->indention && indention;
    e->open_ended = 0;
}

static void write_line_break(E *e, ucs br)
{
    char tmp[4];
    int k;
    if (!br) br = '\n';
    k = utf8_put(tmp, br);
    e_raw(e, tmp, (size_t)k);
    e->whitespace = 1;
    e->indention = 1;
    e->column = 0;
}

static void write_indent(E *e)
{
    long indent = e->indent == IND_NONE ? 0 : e->indent;
    if (!e->indention || e->column > indent || (e->column == indent && !e->whitespace)) write_line_break(e, 0);
    if (e->column < indent) {
        e->whitespace = 1;
        while (e->column < indent) {
            e_raw(e, " ", 1);
            e->column++;
        }
    }
}

static void increase_indent(E *e, int flow, int indentless)
{
    if (e->nind + 1 > e->capind) {
        size_t nc = e->capind ? e->capind * 2 : 16;
        long *ni = (long *)realloc(e->indents, nc * sizeof(long));
        if (!ni) { e->oom = 1; return; }
        e->indents = ni;
        e->capind = nc;
    }
    e->indents[e->nind++] = e->indent;
    if (e->indent == IND_NONE) e->indent = flow ? BEST_INDENT : 0;
    else if (!indentless) e->indent += BEST_INDENT;
}

static void pop_indent(E *e)
{
    if (e->nind) e->indent = e->indents[--e->nind];
}

#define E_BREAK(c) ((c) == '\n' || (c) == 0x85 || (c) == 0x2028 || (c) == 0x2029)
#define E_WSZ(c) ((c) == 0 || (c) == ' ' || (c) == '\t' || (c) == '\r' || E_BREAK(c))

static void analyze_scalar(escalar *a)
{
    const ucs *s = a->t;
    size_t n = a->n, index;
    int block_ind = 0, flow_ind = 0, line_breaks = 0, special = 0;
    int leading_space = 0, leading_break = 0, trailing_space = 0, trailing_break = 0;
    int break_space = 0, space_break = 0;
    int preceded_ws, followed_ws, prev_space = 0, prev_break = 0;
    if (n == 0) {
        a->empty = 1; a->multiline = 0;
        a->allow_flow_plain = 0; a->allow_block_plain = 1;
        a->allow_single_quoted = 1; a->allow_double_quoted = 1; a->allow_block = 0;
        return;
    }
    a->empty = 0;
    if (n >= 3 && ((s[0] == '-' && s[1] == '-' && s[2] == '-') || (s[0] == '.' && s[1] == '.' && s[2] == '.'))) {
        block_ind = 1;
        flow_ind = 1;
    }
    preceded_ws = 1;
    followed_ws = (n == 1 || E_WSZ(s[1]));
    for (index = 0; index < n; index++) {
        ucs ch = s[index];
        if (index == 0) {
            if (ch && strchr("#,[]{}&*!|>'\"%@`", (int)(ch < 128 ? ch : 1))) { flow_ind = 1; block_ind = 1; }
            if (ch == '?' || ch == ':') { flow_ind = 1; if (followed_ws) block_ind = 1; }
            if (ch == '-' && followed_ws) { flow_ind = 1; block_ind = 1; }
        } else {
            if (ch == ',' || ch == '?' || ch == '[' || ch == ']' || ch == '{' || ch == '}') flow_ind = 1;
            if (ch == ':') { flow_ind = 1; if (followed_ws) block_ind = 1; }
            if (ch == '#' && preceded_ws) { flow_ind = 1; block_ind = 1; }
        }
        if (E_BREAK(ch)) line_breaks = 1;
        if (!(ch == '\n' || (ch >= 0x20 && ch <= 0x7E))) {
            if ((ch == 0x85 || (ch >= 0xA0 && ch <= 0xD7FF) || (ch >= 0xE000 && ch <= 0xFFFD) ||
                 (ch >= 0x10000 && ch < 0x10FFFF)) && ch != 0xFEFF) {
                /* unicode character; allowed (allow_unicode=True) */
            } else {
                special = 1;
            }
        }
        if (ch == ' ') {
            if (index == 0) leading_space = 1;
            if (index == n - 1) trailing_space = 1;
            if (prev_break) break_space = 1;
            prev_space = 1; prev_break = 0;
        } else if (E_BREAK(ch)) {
            if (index == 0) leading_break = 1;
            if (index == n - 1) trailing_break = 1;
            if (prev_space) space_break = 1;
            prev_space = 0; prev_break = 1;
        } else {
            prev_space = 0; prev_break = 0;
        }
        preceded_ws = E_WSZ(ch);
        followed_ws = (index + 2 >= n) || E_WSZ(s[index + 2]);
    }
    a->allow_flow_plain = a->allow_block_plain = a->allow_single_quoted = a->allow_double_quoted = a->allow_block = 1;
    if (leading_space || leading_break || trailing_space || trailing_break) a->allow_flow_plain = a->allow_block_plain = 0;
    if (trailing_space) a->allow_block = 0;
    if (break_space) a->allow_flow_plain = a->allow_block_plain = a->allow_single_quoted = 0;
    if (space_break || special) a->allow_flow_plain = a->allow_block_plain = a->allow_single_quoted = a->allow_block = 0;
    if (line_breaks) a->allow_flow_plain = a->allow_block_plain = 0;
    if (flow_ind) a->allow_flow_plain = 0;
    if (block_ind) a->allow_block_plain = 0;
    a->multiline = line_breaks;
}

static void write_plain(E *e, const ucs *t, size_t n, int split)
{
    int spaces = 0, breaks = 0;
    size_t start = 0, end = 0;
    if (e->root_ctx) e->open_ended = 1;
    if (!n) return;
    if (!e->whitespace) e_str(e, " ");
    e->whitespace = 0;
    e->indention = 0;
    while (end <= n) {
        ucs ch = end < n ? t[end] : 0;
        int none = end >= n;
        if (spaces) {
            if (none || ch != ' ') {
                if (start + 1 == end && e->column > BEST_WIDTH && split) {
                    write_indent(e);
                    e->whitespace = 0;
                    e->indention = 0;
                } else {
                    e_cps(e, t, start, end);
                }
                start = end;
            }
        } else if (breaks) {
            if (none || !E_BREAK(ch)) {
                size_t i;
                if (t[start] == '\n') write_line_break(e, 0);
                for (i = start; i < end; i++) write_line_break(e, t[i]);
                write_indent(e);
                e->whitespace = 0;
                e->indention = 0;
                start = end;
            }
        } else if (none || ch == ' ' || E_BREAK(ch)) {
            e_cps(e, t, start, end);
            start = end;
        }
        if (!none) {
            spaces = ch == ' ';
            breaks = E_BREAK(ch);
        }
        end++;
    }
}

static void write_single_quoted(E *e, const ucs *t, size_t n, int split)
{
    int spaces = 0, breaks = 0;
    size_t start = 0, end = 0;
    write_indicator(e, "'", 1, 0, 0);
    while (end <= n) {
        ucs ch = end < n ? t[end] : 0;
        int none = end >= n;
        if (spaces) {
            if (none || ch != ' ') {
                if (start + 1 == end && e->column > BEST_WIDTH && split && start != 0 && end != n) {
                    write_indent(e);
                } else {
                    e_cps(e, t, start, end);
                }
                start = end;
            }
        } else if (breaks) {
            if (none || !E_BREAK(ch)) {
                size_t i;
                if (t[start] == '\n') write_line_break(e, 0);
                for (i = start; i < end; i++) write_line_break(e, t[i]);
                write_indent(e);
                start = end;
            }
        } else if (none || ch == ' ' || E_BREAK(ch) || ch == '\'') {
            if (start < end) {
                e_cps(e, t, start, end);
                start = end;
            }
        }
        if (!none && ch == '\'') {
            e_raw(e, "''", 2);
            e->column += 2;
            start = end + 1;
        }
        if (!none) {
            spaces = ch == ' ';
            breaks = E_BREAK(ch);
        }
        end++;
    }
    write_indicator(e, "'", 0, 0, 0);
}

static void write_double_quoted(E *e, const ucs *t, size_t n, int split)
{
    size_t start = 0, end = 0;
    write_indicator(e, "\"", 1, 0, 0);
    while (end <= n) {
        ucs ch = end < n ? t[end] : 0;
        int none = end >= n;
        if (none || ch == '"' || ch == '\\' || ch == 0x85 || ch == 0x2028 || ch == 0x2029 || ch == 0xFEFF ||
            !((ch >= 0x20 && ch <= 0x7E) || (ch >= 0xA0 && ch <= 0xD7FF) || (ch >= 0xE000 && ch <= 0xFFFD))) {
            if (start < end) {
                e_cps(e, t, start, end);
                start = end;
            }
            if (!none) {
                char data[16];
                const char *rep = NULL;
                switch (ch) {
                case 0: rep = "0"; break;
                case 7: rep = "a"; break;
                case 8: rep = "b"; break;
                case 9: rep = "t"; break;
                case 10: rep = "n"; break;
                case 11: rep = "v"; break;
                case 12: rep = "f"; break;
                case 13: rep = "r"; break;
                case 27: rep = "e"; break;
                case '"': rep = "\""; break;
                case '\\': rep = "\\"; break;
                case 0x85: rep = "N"; break;
                case 0xA0: rep = "_"; break;
                case 0x2028: rep = "L"; break;
                case 0x2029: rep = "P"; break;
                default: break;
                }
                if (rep) sprintf(data, "\\%s", rep);
                else if (ch <= 0xFF) sprintf(data, "\\x%02X", (unsigned)ch);
                else if (ch <= 0xFFFF) sprintf(data, "\\u%04X", (unsigned)ch);
                else sprintf(data, "\\U%08X", (unsigned)ch);
                e_str(e, data);
                start = end + 1;
            }
        }
        if (end > 0 && end + 1 < n && (ch == ' ' || start >= end) &&
            e->column + ((long)end - (long)start) > BEST_WIDTH && split) {
            if (start < end) {
                e_cps(e, t, start, end);
                start = end;
            }
            e_str(e, "\\");
            write_indent(e);
            e->whitespace = 0;
            e->indention = 0;
            if (t[start] == ' ') e_str(e, "\\");
        }
        end++;
    }
    write_indicator(e, "\"", 0, 0, 0);
}

/* Python repr(float) (shortest round-trip), then PyYAML's tweaks */
static void float_repr(double d, char *out)
{
    char buf[48], digits[24];
    int prec, nd = 0, exp10 = 0, neg = 0, i;
    char *q;
    size_t o = 0;
    if (d != d) { strcpy(out, ".nan"); return; }
    if (d > DBL_MAX) { strcpy(out, ".inf"); return; }
    if (d < -DBL_MAX) { strcpy(out, "-.inf"); return; }
    for (prec = 1; prec <= 17; prec++) {
        int ok;
        double back;
        size_t k;
        snprintf(buf, sizeof(buf), "%.*e", prec - 1, d);
        for (k = 0; buf[k]; k++) if (buf[k] != '-' && buf[k] != '+' && buf[k] != 'e' && !DG(buf[k])) buf[k] = '.';
        back = c_strtod(buf, strlen(buf), &ok);
        if (ok && back == d) break;
    }
    q = buf;
    if (*q == '-') { neg = 1; q++; }
    while (*q && *q != 'e') {
        if (DG(*q) && nd < 20) digits[nd++] = *q;
        q++;
    }
    if (*q == 'e') exp10 = atoi(q + 1);
    while (nd > 1 && digits[nd - 1] == '0') nd--;
    digits[nd] = 0;
    if (neg) out[o++] = '-';
    if (exp10 >= -4 && exp10 < 16) {
        if (exp10 >= 0) {
            for (i = 0; i <= exp10; i++) out[o++] = i < nd ? digits[i] : '0';
            out[o++] = '.';
            if (nd > exp10 + 1) for (i = exp10 + 1; i < nd; i++) out[o++] = digits[i];
            else out[o++] = '0';
        } else {
            out[o++] = '0';
            out[o++] = '.';
            for (i = 0; i < -exp10 - 1; i++) out[o++] = '0';
            for (i = 0; i < nd; i++) out[o++] = digits[i];
        }
        out[o] = 0;
    } else {
        out[o++] = digits[0];
        out[o++] = '.';   /* PyYAML: '1e+20' -> '1.0e+20' */
        if (nd > 1) for (i = 1; i < nd; i++) out[o++] = digits[i];
        else out[o++] = '0';
        sprintf(out + o, "e%c%02d", exp10 < 0 ? '-' : '+', exp10 < 0 ? -exp10 : exp10);
    }
}

/* decode UTF-8 (invalid bytes map to U+0000..U+00FF) */
static ucs *decode_lenient(const char *s, size_t n, size_t *outn)
{
    ucs *t = (ucs *)malloc((n + 1) * sizeof(ucs));
    size_t i = 0, k = 0;
    if (!t) return NULL;
    while (i < n) {
        ucs c;
        size_t used = utf8_get((const unsigned char *)s + i, n - i, &c);
        if (!used) { c = (unsigned char)s[i]; used = 1; }
        t[k++] = c;
        i += used;
    }
    *outn = k;
    return t;
}

static int prep_scalar(E *e, const wy_node *nd, escalar *sc)
{
    char tmp[64];
    const char *txt = tmp;
    size_t len;
    memset(sc, 0, sizeof(*sc));
    switch (nd->type) {
    case WY_NULL: strcpy(tmp, "null"); break;
    case WY_BOOL: strcpy(tmp, nd->b ? "true" : "false"); break;
    case WY_INT: sprintf(tmp, "%lld", nd->i); break;
    case WY_FLOAT: float_repr(nd->f, tmp); break;
    default: txt = nd->s ? nd->s : ""; break;
    }
    len = nd->type == WY_STR ? (nd->s ? nd->slen : 0) : strlen(tmp);
    sc->t = decode_lenient(txt, len, &sc->n);
    if (!sc->t) { e->oom = 1; return 0; }
    if (nd->type == WY_STR) {
        sc->implicit0 = resolve_plain(txt, len) == TG_STR;
        sc->implicit1 = 1;
    } else {
        sc->implicit0 = 1;
        sc->implicit1 = 0;
    }
    analyze_scalar(sc);
    return 1;
}

static int check_simple_key(const wy_node *k, const escalar *sc)
{
    /* PyYAML counts the length of the prepared tag too ("!!str", "!!int", ...) */
    static const size_t taglen[] = {6, 6, 5, 7, 5};
    if (k->type == WY_SEQ || k->type == WY_MAP) return k->n == 0;
    return sc->n + taglen[k->type] < 128 && !sc->empty && !sc->multiline;
}

static int choose_style(E *e, const escalar *a)
{
    if (a->implicit0) {
        if (!(e->sk_ctx && (a->empty || a->multiline)) &&
            ((e->flow_level && a->allow_flow_plain) || (!e->flow_level && a->allow_block_plain)))
            return 0;
    }
    if (a->allow_single_quoted && !(e->sk_ctx && a->multiline)) return '\'';
    return '"';
}

static void emit_node(E *e, const wy_node *nd, int root, int seq, int map, int sk, escalar *pre);

static void emit_scalar(E *e, const wy_node *nd, escalar *pre)
{
    escalar local;
    escalar *sc = pre;
    int style;
    if (!sc) {
        if (!prep_scalar(e, nd, &local)) return;
        sc = &local;
    }
    increase_indent(e, 1, 0);
    style = choose_style(e, sc);
    if (style == 0 && !sc->implicit0) style = '\'';
    if (!((style == 0 && sc->implicit0) || (style != 0 && sc->implicit1))) {
        /* a tag would be required (never happens for representer output) */
        static const char *const tg[] = {"!!null", "!!bool", "!!int", "!!float", "!!str"};
        write_indicator(e, tg[nd->type <= WY_STR ? nd->type : WY_STR], 1, 0, 0);
    }
    if (style == '"') write_double_quoted(e, sc->t, sc->n, !e->sk_ctx);
    else if (style == '\'') write_single_quoted(e, sc->t, sc->n, !e->sk_ctx);
    else write_plain(e, sc->t, sc->n, !e->sk_ctx);
    pop_indent(e);
    free(sc->t);
    sc->t = NULL;
}

/* ---- key ordering (sorted() semantics; unsortable -> insertion order) ---- */
static int num_cmp(const wy_node *a, const wy_node *b)
{
    if (a->type != WY_FLOAT && b->type != WY_FLOAT) {
        long long x = a->type == WY_BOOL ? a->b : a->i, y = b->type == WY_BOOL ? b->b : b->i;
        return x < y ? -1 : x > y;
    }
    if (a->type == WY_FLOAT && b->type == WY_FLOAT) return a->f < b->f ? -1 : a->f > b->f;
    {
        int flip = a->type != WY_FLOAT; /* make `a` the float */
        const wy_node *fa = flip ? b : a, *ib = flip ? a : b;
        long long iv = ib->type == WY_BOOL ? ib->b : ib->i;
        double f = fa->f;
        int r;
        if (f != f) r = 0;
        else if (f >= 9223372036854775808.0) r = 1;
        else if (f < -9223372036854775808.0) r = -1;
        else {
            double fl = floor(f);
            long long t = (long long)fl;
            if (t < iv) r = -1;
            else if (t > iv) r = 1;
            else r = f > fl ? 1 : 0;
        }
        return flip ? -r : r;
    }
}

static int key_cmp(const wy_node *a, const wy_node *b)
{
    if (a->type == WY_STR) {
        size_t m = a->slen < b->slen ? a->slen : b->slen;
        int c = m ? memcmp(a->s, b->s, m) : 0;
        if (c) return c;
        return a->slen < b->slen ? -1 : a->slen > b->slen;
    }
    return num_cmp(a, b);
}

static void merge_sort(size_t *idx, size_t *tmp, size_t n, wy_node *const *keys)
{
    size_t mid, i, j, k;
    if (n < 2) return;
    mid = n / 2;
    merge_sort(idx, tmp, mid, keys);
    merge_sort(idx + mid, tmp, n - mid, keys);
    i = 0; j = mid; k = 0;
    while (i < mid && j < n) {
        if (key_cmp(keys[idx[j]], keys[idx[i]]) < 0) tmp[k++] = idx[j++];
        else tmp[k++] = idx[i++];
    }
    while (i < mid) tmp[k++] = idx[i++];
    while (j < n) tmp[k++] = idx[j++];
    memcpy(idx, tmp, n * sizeof(size_t));
}

static size_t *sorted_order(E *e, const wy_node *m)
{
    size_t *idx, *tmp, i;
    int all_str = 1, all_num = 1;
    idx = (size_t *)malloc((m->n ? m->n : 1) * sizeof(size_t));
    if (!idx) { e->oom = 1; return NULL; }
    for (i = 0; i < m->n; i++) {
        const wy_node *k = m->keys[i];
        idx[i] = i;
        if (!k || k->type != WY_STR) all_str = 0;
        if (!k || !knum(k)) all_num = 0;
    }
    if (m->n < 2 || !(all_str || all_num)) return idx;
    tmp = (size_t *)malloc(m->n * sizeof(size_t));
    if (!tmp) { e->oom = 1; free(idx); return NULL; }
    merge_sort(idx, tmp, m->n, m->keys);
    free(tmp);
    return idx;
}

static const wy_node null_node = {WY_NULL, 0, 0, 0.0, NULL, 0, 0, NULL, NULL};

static void emit_node(E *e, const wy_node *nd, int root, int seq, int map, int sk, escalar *pre)
{
    size_t i;
    if (e->oom) { if (pre) { free(pre->t); pre->t = NULL; } return; }
    if (!nd) nd = &null_node;
    e->root_ctx = root; e->seq_ctx = seq; e->map_ctx = map; e->sk_ctx = sk;
    if (nd->type == WY_SEQ || nd->type == WY_MAP) {
        int isseq = nd->type == WY_SEQ;
        if (e->flow_level || nd->n == 0) {
            /* flow collection: only ever empty here */
            write_indicator(e, isseq ? "[" : "{", 1, 1, 0);
            e->flow_level++;
            increase_indent(e, 1, 0);
            for (i = 0; i < nd->n; i++) {
                if (i) write_indicator(e, ",", 0, 0, 0);
                if (e->column > BEST_WIDTH) write_indent(e);
                if (isseq) {
                    emit_node(e, nd->items[i], 0, 1, 0, 0, NULL);
                } else {
                    escalar ks;
                    const wy_node *k = nd->keys[i] ? nd->keys[i] : &null_node;
                    int ksc = !(k->type == WY_SEQ || k->type == WY_MAP);
                    memset(&ks, 0, sizeof(ks));
                    if (ksc && !prep_scalar(e, k, &ks)) return;
                    if (check_simple_key(k, &ks)) {
                        emit_node(e, k, 0, 0, 1, 1, ksc ? &ks : NULL);
                        write_indicator(e, ":", 0, 0, 0);
                    } else {
                        write_indicator(e, "?", 1, 0, 0);
                        emit_node(e, k, 0, 0, 1, 0, ksc ? &ks : NULL);
                        if (e->column > BEST_WIDTH) write_indent(e);
                        write_indicator(e, ":", 1, 0, 0);
                    }
                    emit_node(e, nd->items[i], 0, 0, 1, 0, NULL);
                }
            }
            pop_indent(e);
            e->flow_level--;
            write_indicator(e, isseq ? "]" : "}", 0, 0, 0);
        } else if (isseq) {
            int indentless = e->map_ctx && !e->indention;
            increase_indent(e, 0, indentless);
            for (i = 0; i < nd->n; i++) {
                write_indent(e);
                write_indicator(e, "-", 1, 0, 1);
                emit_node(e, nd->items[i], 0, 1, 0, 0, NULL);
            }
            pop_indent(e);
        } else {
            size_t *order = sorted_order(e, nd);
            if (!order) return;
            increase_indent(e, 0, 0);
            for (i = 0; i < nd->n && !e->oom; i++) {
                size_t j = order[i];
                const wy_node *k = nd->keys[j] ? nd->keys[j] : &null_node;
                escalar ks;
                int ksc = !(k->type == WY_SEQ || k->type == WY_MAP);
                memset(&ks, 0, sizeof(ks));
                write_indent(e);
                if (ksc && !prep_scalar(e, k, &ks)) break;
                if (check_simple_key(k, &ks)) {
                    emit_node(e, k, 0, 0, 1, 1, ksc ? &ks : NULL);
                    write_indicator(e, ":", 0, 0, 0);
                } else {
                    write_indicator(e, "?", 1, 0, 1);
                    emit_node(e, k, 0, 0, 1, 0, ksc ? &ks : NULL);
                    write_indent(e);
                    write_indicator(e, ":", 1, 0, 1);
                }
                emit_node(e, nd->items[j], 0, 0, 1, 0, NULL);
            }
            free(order);
            pop_indent(e);
        }
    } else {
        emit_scalar(e, nd, pre);
    }
}

char *wy_emit(const wy_node *node, size_t *outlen)
{
    E e;
    memset(&e, 0, sizeof(e));
    e.indent = IND_NONE;
    e.whitespace = 1;
    e.indention = 1;
    if (!node) node = &null_node;
    /* document start is always implicit (the root event always carries a tag) */
    emit_node(&e, node, 1, 0, 0, 0, NULL);
    /* document end (implicit) */
    write_indent(&e);
    /* stream end */
    if (e.open_ended) {
        write_indicator(&e, "...", 1, 0, 0);
        write_indent(&e);
    }
    free(e.indents);
    if (e.oom) {
        free(e.d);
        return NULL;
    }
    if (!e.d) {
        e.d = (char *)malloc(1);
        if (!e.d) return NULL;
        e.d[0] = 0;
    }
    if (outlen) *outlen = e.n;
    return e.d;
}
