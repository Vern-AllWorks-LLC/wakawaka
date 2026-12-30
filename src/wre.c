/* wre.c — backtracking regex engine (Python `re` compatible subset).
 *
 * Pattern -> AST -> linear program for a backtracking VM that keeps its
 * choice points on an explicit heap stack (no C recursion per character).
 * Single-character atoms under a quantifier (a*, [^x]+?, .{2,5}) run as a
 * tight loop with one choice point, so `a*` over megabytes is cheap.
 * C recursion happens only per nesting level of the pattern (parser, code
 * generator, lookaround sub-matches), which is bounded by WRE_MAX_DEPTH. */
#include "wre.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WRE_STEP_LIMIT 10000000LL /* base step budget per wre_exec call */
#define WRE_STEP_PER_BYTE 16LL    /* extra budget per subject byte searched */
#define WRE_MAX_PROG 2000000     /* max program size (instructions) */
#define WRE_MAX_DEPTH 200        /* max group nesting */
#define WRE_MAX_REPEAT 1000000000L

typedef int32_t cp_t;

/* ---------------------------------------------------------------- UTF-8 */

/* Decode one char at s[i] (i < n). Invalid bytes decode as 0x110000+byte
 * with length 1 so they never collide with real code points. */
static int u8dec(const unsigned char *s, size_t n, size_t i, cp_t *cp)
{
    unsigned c = s[i], b;
    uint32_t v, mn;
    int len, k;
    if (c < 0x80) { *cp = (cp_t)c; return 1; }
    if (c >= 0xC2 && c <= 0xDF) { len = 2; v = c & 0x1F; mn = 0x80; }
    else if (c >= 0xE0 && c <= 0xEF) { len = 3; v = c & 0x0F; mn = 0x800; }
    else if (c >= 0xF0 && c <= 0xF4) { len = 4; v = c & 0x07; mn = 0x10000; }
    else goto bad;
    if (n - i < (size_t)len) goto bad;
    for (k = 1; k < len; k++) {
        b = s[i + (size_t)k];
        if ((b & 0xC0) != 0x80) goto bad;
        v = (v << 6) | (b & 0x3F);
    }
    if (v < mn || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) goto bad;
    *cp = (cp_t)v;
    return len;
bad:
    *cp = (cp_t)(0x110000 + c);
    return 1;
}

/* Start of the char that ends at pos (pos > lo; result >= lo). */
static size_t u8back(const unsigned char *s, size_t pos, size_t lo)
{
    size_t k;
    cp_t c;
    for (k = 4; k >= 2; k--)
        if (pos - lo >= k && u8dec(s, pos, pos - k, &c) == (int)k) return pos - k;
    return pos - 1;
}

static int u8enc(cp_t c, char *o)
{
    if (c < 0x80) { o[0] = (char)c; return 1; }
    if (c < 0x800) {
        o[0] = (char)(0xC0 | (c >> 6)); o[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        o[0] = (char)(0xE0 | (c >> 12)); o[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        o[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (c >> 18)); o[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((c >> 6) & 0x3F)); o[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

/* ------------------------------------------------------ char predicates */

static int is_d(cp_t c) { return c >= '0' && c <= '9'; }
static int is_w(cp_t c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || is_d(c) || c == '_';
}
static int is_s(cp_t c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
static cp_t lower(cp_t c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static cp_t swapcase(cp_t c)
{
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c >= 'a' && c <= 'z') return c - 32;
    return c;
}

/* ------------------------------------------------------------- classes */

enum { CB_D = 1, CB_ND = 2, CB_W = 4, CB_NW = 8, CB_S = 16, CB_NS = 32 };

typedef struct {
    uint32_t bm[4]; /* final membership for code points < 128 */
    int neg, bits, nr, cap;
    cp_t *r;        /* nr pairs lo,hi */
} wclass;

static int cl_bits(int bits, cp_t c)
{
    return ((bits & CB_D) && is_d(c)) || ((bits & CB_ND) && !is_d(c)) ||
           ((bits & CB_W) && is_w(c)) || ((bits & CB_NW) && !is_w(c)) ||
           ((bits & CB_S) && is_s(c)) || ((bits & CB_NS) && !is_s(c));
}

static int cl_raw(const wclass *k, cp_t c)
{
    int i;
    if (cl_bits(k->bits, c)) return 1;
    for (i = 0; i < k->nr; i++)
        if (c >= k->r[2 * i] && c <= k->r[2 * i + 1]) return 1;
    return 0;
}

static int cl_has(const wclass *k, cp_t c)
{
    if (c < 128) return (int)((k->bm[c >> 5] >> (c & 31)) & 1u);
    return cl_raw(k, c) ^ k->neg;
}

static void cl_finish(wclass *k, int icase)
{
    cp_t c;
    memset(k->bm, 0, sizeof k->bm);
    for (c = 0; c < 128; c++) {
        int in = cl_raw(k, c);
        if (!in && icase && swapcase(c) != c) in = cl_raw(k, swapcase(c));
        if (in ^ k->neg) k->bm[c >> 5] |= 1u << (c & 31);
    }
}

/* ----------------------------------------------------------------- AST */

enum {
    N_EMPTY, N_CHAR, N_ANY, N_CLASS, /* single-char atoms: N_CHAR..N_CLASS */
    N_BOL, N_EOL, N_SBEG, N_SEND, N_WORDB, N_NWORDB, /* assertions */
    N_GROUP, N_CAT, N_ALT, N_REP, N_BREF, N_LOOK, N_COND
};

typedef struct {
    int type, fl, a, b, c, kid, next, last;
} node;

/* ------------------------------------------------------------- program */

enum {
    I_CHAR, I_ANY, I_CLASS, I_BOL, I_EOL, I_SBEG, I_SEND, I_WORDB, I_NWORDB,
    I_SPLIT, I_JMP, I_SAVE, I_MARK, I_CHK, I_SREP, I_BREF, I_LOOK, I_COND, I_MATCH
};

typedef struct {
    unsigned char op, fl;
    int x, y, z;
} inst;

struct wre {
    inst *prog;
    int nprog;
    wclass *cl;
    int ncl;
    int ngroups, nregs;
    char **gname; /* gname[i] for group i (1-based), may be NULL */
    int firstbyte; /* byte every match must start with, or -1 */
    int anchored;  /* match can only start at offset 0 */
};

/* -------------------------------------------------------------- parser */

typedef struct {
    const unsigned char *s;
    size_t n, i;
    node *nd;
    int nn, ndcap;
    wclass *cl;
    int ncl, clcap;
    int ngroups, gcap;
    char **gname;
    unsigned char *gclosed;
    int *gnode; /* N_GROUP node of each closed group, or -1 */
    int depth, at_start;
    int no_merge;  /* next parse_alt must keep its ALT node (conditionals) */
    int lb_groups; /* inside a lookbehind: first group number defined in it, else -1 */
    inst *prog;
    int np, pcap, nregs;
    int failed;
    char err[160];
} P;

static void *xrealloc(void *p, size_t n)
{
    return realloc(p, n ? n : 1);
}

static int perr(P *p, const char *msg)
{
    if (!p->failed) {
        p->failed = 1;
        snprintf(p->err, sizeof p->err, "%s at position %lu", msg, (unsigned long)p->i);
    }
    return -1;
}

static int newnode(P *p, int type, int fl)
{
    node *x;
    if (p->nn == p->ndcap) {
        int nc = p->ndcap ? p->ndcap * 2 : 64;
        void *t = xrealloc(p->nd, (size_t)nc * sizeof(node));
        if (!t) return perr(p, "out of memory");
        p->nd = (node *)t;
        p->ndcap = nc;
    }
    x = &p->nd[p->nn];
    memset(x, 0, sizeof *x);
    x->type = type;
    x->fl = fl;
    x->kid = x->next = x->last = -1;
    return p->nn++;
}

static void addkid(P *p, int parent, int kid)
{
    node *x = &p->nd[parent];
    if (x->last < 0) x->kid = kid;
    else p->nd[x->last].next = kid;
    p->nd[parent].last = kid;
}

static int pk(P *p) { return p->i < p->n ? p->s[p->i] : -1; }
static int pkat(P *p, size_t off) { return p->i + off < p->n ? p->s[p->i + off] : -1; }

static cp_t getcp(P *p)
{
    cp_t c;
    p->i += (size_t)u8dec(p->s, p->n, p->i, &c);
    return c;
}

static void skipws(P *p, int fl)
{
    if (!(fl & WRE_VERBOSE)) return;
    while (p->i < p->n) {
        int c = p->s[p->i];
        if (c == ' ' || (c >= '\t' && c <= '\r')) p->i++;
        else if (c == '#') {
            while (p->i < p->n && p->s[p->i] != '\n') p->i++;
        } else break;
    }
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static int isoct(int c) { return c >= '0' && c <= '7'; }

/* Escape kinds returned by parse_escape. */
enum { E_LIT, E_CLASS, E_ASSERT, E_BREF };

/* Parse an escape; p->i points after the backslash. */
static int parse_escape(P *p, int in_class, cp_t *val)
{
    int c, k, h;
    cp_t v;
    if (p->i >= p->n) return perr(p, "bad escape (end of pattern)");
    c = pk(p);
    if (c >= 0x80) { *val = getcp(p); return E_LIT; }
    p->i++;
    switch (c) {
    case 'n': *val = '\n'; return E_LIT;
    case 't': *val = '\t'; return E_LIT;
    case 'r': *val = '\r'; return E_LIT;
    case 'f': *val = '\f'; return E_LIT;
    case 'v': *val = '\v'; return E_LIT;
    case 'a': *val = 7; return E_LIT;
    case 'd': *val = CB_D; return E_CLASS;
    case 'D': *val = CB_ND; return E_CLASS;
    case 'w': *val = CB_W; return E_CLASS;
    case 'W': *val = CB_NW; return E_CLASS;
    case 's': *val = CB_S; return E_CLASS;
    case 'S': *val = CB_NS; return E_CLASS;
    case 'b':
        if (in_class) { *val = 8; return E_LIT; }
        *val = N_WORDB; return E_ASSERT;
    case 'B': case 'A': case 'Z':
        if (in_class) { p->i--; return perr(p, "bad escape in character class"); }
        *val = c == 'B' ? N_NWORDB : c == 'A' ? N_SBEG : N_SEND;
        return E_ASSERT;
    case 'x': case 'u': case 'U':
        k = c == 'x' ? 2 : c == 'u' ? 4 : 8;
        v = 0;
        while (k-- > 0) {
            h = hexval(pk(p));
            if (h < 0) return perr(p, "incomplete escape");
            v = v * 16 + h;
            p->i++;
            if (v > 0x10FFFF) return perr(p, "bad escape (code point out of range)");
        }
        *val = v;
        return E_LIT;
    }
    if (c >= '0' && c <= '9') {
        if (in_class || c == '0') {
            if (!isoct(c)) { p->i--; return perr(p, "bad escape"); }
            v = c - '0';
            for (k = 0; k < 2 && isoct(pk(p)); k++) v = v * 8 + (pk(p) - '0'), p->i++;
            if (v > 0377) return perr(p, "octal escape value outside of range 0-0o377");
            *val = v;
            return E_LIT;
        }
        v = c - '0';
        if (pk(p) >= '0' && pk(p) <= '9') {
            if (isoct(c) && isoct(pk(p)) && isoct(pkat(p, 1))) {
                v = (c - '0') * 64 + (pk(p) - '0') * 8 + (pkat(p, 1) - '0');
                p->i += 2;
                if (v > 0377) return perr(p, "octal escape value outside of range 0-0o377");
                *val = v;
                return E_LIT;
            }
            v = v * 10 + (pk(p) - '0');
            p->i++;
        }
        if (v > p->ngroups) return perr(p, "invalid group reference");
        if (!p->gclosed[v]) return perr(p, "cannot refer to an open group");
        *val = v;
        return E_BREF;
    }
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
        p->i--;
        return perr(p, "bad escape");
    }
    *val = (cp_t)c;
    return E_LIT;
}

static int cl_add(P *p, wclass *k, cp_t lo, cp_t hi)
{
    if (k->nr == k->cap) {
        int nc = k->cap ? k->cap * 2 : 8;
        void *t = xrealloc(k->r, (size_t)nc * 2 * sizeof(cp_t));
        if (!t) return perr(p, "out of memory");
        k->r = (cp_t *)t;
        k->cap = nc;
    }
    k->r[2 * k->nr] = lo;
    k->r[2 * k->nr + 1] = hi;
    k->nr++;
    return 0;
}

/* p->i points after '['. */
static int parse_class(P *p, int fl)
{
    wclass *k;
    int idx, first = 1, kind, nd;
    cp_t lo, hi;
    if (p->ncl == p->clcap) {
        int nc = p->clcap ? p->clcap * 2 : 8;
        void *t = xrealloc(p->cl, (size_t)nc * sizeof(wclass));
        if (!t) return perr(p, "out of memory");
        p->cl = (wclass *)t;
        p->clcap = nc;
    }
    idx = p->ncl++;
    k = &p->cl[idx];
    memset(k, 0, sizeof *k);
    if (pk(p) == '^') { k->neg = 1; p->i++; }
    for (;;) {
        if (p->i >= p->n) return perr(p, "unterminated character set");
        if (pk(p) == ']' && !first) { p->i++; break; }
        first = 0;
        if (pk(p) == '\\') {
            p->i++;
            kind = parse_escape(p, 1, &lo);
            if (kind < 0) return -1;
        } else {
            kind = E_LIT;
            lo = getcp(p);
        }
        k = &p->cl[idx];
        if (pk(p) == '-' && pkat(p, 1) != ']' && pkat(p, 1) >= 0) {
            p->i++;
            if (kind != E_LIT) return perr(p, "bad character range");
            if (pk(p) == '\\') {
                p->i++;
                kind = parse_escape(p, 1, &hi);
                if (kind < 0) return -1;
                if (kind != E_LIT) return perr(p, "bad character range");
            } else hi = getcp(p);
            if (hi < lo) return perr(p, "bad character range");
            if (cl_add(p, k, lo, hi) < 0) return -1;
        } else if (kind == E_CLASS) {
            k->bits |= (int)lo;
        } else if (cl_add(p, k, lo, lo) < 0) return -1;
    }
    cl_finish(&p->cl[idx], fl & WRE_ICASE);
    nd = newnode(p, N_CLASS, fl);
    if (nd >= 0) p->nd[nd].a = idx;
    return nd;
}

/* Returns 1 if a quantifier was consumed, 0 if none (p->i unchanged), -1 on error. */
static int parse_quant(P *p, int *mn, int *mx, int *greedy)
{
    int c = pk(p);
    if (c == '*') { *mn = 0; *mx = -1; p->i++; }
    else if (c == '+') { *mn = 1; *mx = -1; p->i++; }
    else if (c == '?') { *mn = 0; *mx = 1; p->i++; }
    else if (c == '{') {
        size_t save = p->i;
        long lo = -1, hi = -1;
        int comma = 0;
        p->i++;
        while (pk(p) >= '0' && pk(p) <= '9') {
            lo = (lo < 0 ? 0 : lo) * 10 + (pk(p) - '0');
            if (lo > WRE_MAX_REPEAT) return perr(p, "the repetition number is too large");
            p->i++;
        }
        if (pk(p) == ',') {
            comma = 1;
            p->i++;
            while (pk(p) >= '0' && pk(p) <= '9') {
                hi = (hi < 0 ? 0 : hi) * 10 + (pk(p) - '0');
                if (hi > WRE_MAX_REPEAT) return perr(p, "the repetition number is too large");
                p->i++;
            }
        } else hi = lo;
        if (pk(p) != '}' || (lo < 0 && !comma)) { p->i = save; return 0; }
        p->i++;
        *mn = lo < 0 ? 0 : (int)lo;
        *mx = hi < 0 ? -1 : (int)hi;
        if (*mx >= 0 && *mx < *mn) return perr(p, "min repeat greater than max repeat");
    } else return 0;
    *greedy = 1;
    if (pk(p) == '?') { *greedy = 0; p->i++; }
    return 1;
}

static int parse_alt(P *p, int fl);

#define W_INF ((long long)1 << 50)

static long long wsat(long long v) { return v > W_INF ? W_INF : v; }

/* Width range of a node in chars, computed like Python's getwidth(). */
static void width(P *p, int n, long long *lo, long long *hi)
{
    node *x = &p->nd[n];
    long long a, b, c, d;
    int k;
    *lo = *hi = 0;
    switch (x->type) {
    case N_CHAR: case N_ANY: case N_CLASS: *lo = *hi = 1; return;
    case N_GROUP: width(p, x->kid, lo, hi); return;
    case N_CAT:
        for (k = x->kid; k >= 0; k = p->nd[k].next) {
            width(p, k, &a, &b);
            *lo = wsat(*lo + a);
            *hi = wsat(*hi + b);
        }
        return;
    case N_ALT:
        *lo = W_INF;
        for (k = x->kid; k >= 0; k = p->nd[k].next) {
            width(p, k, &a, &b);
            if (a < *lo) *lo = a;
            if (b > *hi) *hi = b;
        }
        return;
    case N_REP:
        width(p, x->kid, &a, &b);
        *lo = (x->a && a > W_INF / x->a) ? W_INF : wsat(a * x->a);
        *hi = x->b < 0 ? (b ? W_INF : 0) : (x->b && b > W_INF / x->b) ? W_INF : wsat(b * x->b);
        return;
    case N_BREF:
        if (p->gnode[x->a] >= 0) width(p, p->gnode[x->a], lo, hi);
        return;
    case N_LOOK:
        if (x->a == 4) width(p, x->kid, lo, hi);
        return;
    case N_COND:
        width(p, x->kid, &a, &b);
        c = d = 0;
        if (x->b >= 0) width(p, x->b, &c, &d);
        *lo = x->b >= 0 && c < a ? c : (x->b >= 0 ? a : 0);
        *hi = b > d ? b : d;
        return;
    default: return;
    }
}

static int minw(P *p, int n) /* nonzero if the node can never match empty */
{
    long long lo, hi;
    width(p, n, &lo, &hi);
    return lo > 0;
}

static int parse_name(P *p, char term, char *buf, size_t bufsz)
{
    size_t k = 0;
    while (p->i < p->n && p->s[p->i] != (unsigned char)term) {
        int c = p->s[p->i];
        int ok = c >= 0x80 || c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (k > 0 && c >= '0' && c <= '9');
        if (!ok) return perr(p, "bad character in group name");
        if (k + 1 >= bufsz) return perr(p, "group name too long");
        buf[k++] = (char)c;
        p->i++;
    }
    if (p->i >= p->n) return perr(p, "missing group name terminator");
    if (k == 0) return perr(p, "missing group name");
    buf[k] = 0;
    p->i++;
    return 0;
}

static int find_name(P *p, const char *name)
{
    int g;
    for (g = 1; g <= p->ngroups; g++)
        if (p->gname[g] && strcmp(p->gname[g], name) == 0) return g;
    return -1;
}

static int flagbit(int c)
{
    switch (c) {
    case 'i': return WRE_ICASE;
    case 'm': return WRE_MULTILINE;
    case 's': return WRE_DOTALL;
    case 'x': return WRE_VERBOSE;
    case 'a': case 'u': case 'L': return 0;
    default: return -1;
    }
}

static int close_paren(P *p)
{
    if (pk(p) != ')') return perr(p, "missing ), unterminated subpattern");
    p->i++;
    return 0;
}

/* Allocate the next capture group number (name may be NULL). */
static int newgroup(P *p, const char *name)
{
    int g = p->ngroups + 1;
    if (g >= p->gcap) {
        int nc = p->gcap * 2;
        void *t = xrealloc(p->gname, (size_t)nc * sizeof(char *));
        if (!t) return perr(p, "out of memory");
        p->gname = (char **)t;
        memset(p->gname + p->gcap, 0, (size_t)(nc - p->gcap) * sizeof(char *));
        t = xrealloc(p->gclosed, (size_t)nc);
        if (!t) return perr(p, "out of memory");
        p->gclosed = (unsigned char *)t;
        memset(p->gclosed + p->gcap, 0, (size_t)(nc - p->gcap));
        t = xrealloc(p->gnode, (size_t)nc * sizeof(int));
        if (!t) return perr(p, "out of memory");
        p->gnode = (int *)t;
        p->gcap = nc;
    }
    p->gnode[g] = -1;
    if (name) {
        size_t L = strlen(name);
        if (!(p->gname[g] = (char *)malloc(L + 1))) return perr(p, "out of memory");
        memcpy(p->gname[g], name, L + 1);
    }
    return p->ngroups = g;
}

static int finish_group(P *p, int g, int fl)
{
    int kid = parse_alt(p, fl), n;
    if (kid < 0 || close_paren(p) < 0) return -1;
    p->gclosed[g] = 1;
    n = newnode(p, N_GROUP, fl);
    if (n < 0) return -1;
    p->nd[n].a = g;
    p->nd[n].kid = kid;
    p->gnode[g] = n;
    p->depth--;
    return n;
}

/* Python restriction on group references inside a lookbehind. */
static int lb_check(P *p, int g)
{
    if (p->lb_groups < 0) return 0;
    if (g > p->ngroups || !p->gclosed[g]) return perr(p, "cannot refer to an open group");
    if (g >= p->lb_groups)
        return perr(p, "cannot refer to group defined in the same lookbehind subpattern");
    return 0;
}

static int finish_look(P *p, int kind, int fl)
{
    int outer = p->lb_groups, kid, n;
    if ((kind == 2 || kind == 3) && outer < 0) p->lb_groups = p->ngroups + 1;
    kid = parse_alt(p, fl);
    p->lb_groups = outer;
    if (kid < 0 || close_paren(p) < 0) return -1;
    n = newnode(p, N_LOOK, fl);
    if (n < 0) return -1;
    p->nd[n].a = kind;
    p->nd[n].kid = kid;
    if (kind == 2 || kind == 3) {
        long long lo, hi;
        width(p, kid, &lo, &hi);
        if (lo != hi || lo > 1000000) return perr(p, "look-behind requires fixed-width pattern");
        p->nd[n].b = (int)lo;
    }
    p->depth--;
    return n;
}

/* p->i points after '('. Returns node, -2 for no node (flags/comment), -1 error. */
static int parse_group(P *p, int *flp)
{
    int fl = *flp, n, kid, g;
    char name[128];
    if (++p->depth > WRE_MAX_DEPTH) return perr(p, "pattern too deeply nested");
    if (pk(p) != '?') {
        g = newgroup(p, NULL);
        return g < 0 ? -1 : finish_group(p, g, fl);
    }
    p->i++;
    switch (pk(p)) {
    case ':':
        p->i++;
        kid = parse_alt(p, fl);
        if (kid < 0 || close_paren(p) < 0) return -1;
        p->depth--;
        return kid;
    case '(': { /* conditional (?(id)yes|no) */
        int yes, no = -1;
        p->i++;
        if (pk(p) >= '0' && pk(p) <= '9') {
            g = 0;
            while (pk(p) >= '0' && pk(p) <= '9') {
                g = g * 10 + (pk(p) - '0');
                if (g > 1000000) return perr(p, "invalid group reference");
                p->i++;
            }
            if (pk(p) != ')') return perr(p, "bad character in group name");
            p->i++;
            if (g == 0) return perr(p, "bad group number");
        } else {
            if (parse_name(p, ')', name, sizeof name) < 0) return -1;
            g = find_name(p, name);
            if (g < 0) return perr(p, "unknown group name");
        }
        if (lb_check(p, g) < 0) return -1;
        p->no_merge = 1;
        kid = parse_alt(p, fl);
        if (kid < 0) return -1;
        if (p->nd[kid].type == N_ALT) {
            yes = p->nd[kid].kid;
            no = p->nd[yes].next;
            if (p->nd[no].next >= 0)
                return perr(p, "conditional backref with more than two branches");
        } else yes = kid;
        if (close_paren(p) < 0) return -1;
        n = newnode(p, N_COND, fl);
        if (n < 0) return -1;
        p->nd[n].a = g;
        p->nd[n].kid = yes;
        p->nd[n].b = no;
        p->depth--;
        return n;
    }
    case '#':
        while (p->i < p->n && p->s[p->i] != ')') p->i++;
        if (close_paren(p) < 0) return -1;
        p->depth--;
        return -2;
    case '=': p->i++; return finish_look(p, 0, fl);
    case '>': p->i++; return finish_look(p, 4, fl); /* atomic group */
    case '!': p->i++; return finish_look(p, 1, fl);
    case '<':
        if (pkat(p, 1) == '=' || pkat(p, 1) == '!') {
            p->i += 2;
            return finish_look(p, p->s[p->i - 1] == '=' ? 2 : 3, fl);
        }
        p->i++;
        goto named;
    case 'P':
        p->i++;
        if (pk(p) == '<') {
            p->i++;
        named:
            if (parse_name(p, '>', name, sizeof name) < 0) return -1;
            if (find_name(p, name) >= 0) return perr(p, "redefinition of group name");
            g = newgroup(p, name);
            return g < 0 ? -1 : finish_group(p, g, fl);
        }
        if (pk(p) == '=') {
            p->i++;
            if (parse_name(p, ')', name, sizeof name) < 0) return -1;
            g = find_name(p, name);
            if (g < 0) return perr(p, "unknown group name");
            if (!p->gclosed[g]) return perr(p, "cannot refer to an open group");
            if (lb_check(p, g) < 0) return -1;
            n = newnode(p, N_BREF, fl);
            if (n < 0) return -1;
            p->nd[n].a = g;
            p->depth--;
            return n;
        }
        return perr(p, "unknown extension ?P");
    default: {
        /* inline flags: (?imsx) global at start, (?imsx-imsx:...) scoped */
        int on = 0, off = 0, b, neg = 0;
        while (p->i < p->n && pk(p) != ')' && pk(p) != ':') {
            if (pk(p) == '-' && !neg) { neg = 1; p->i++; continue; }
            b = flagbit(pk(p));
            if (b < 0) return perr(p, neg || on ? "unknown flag" : "unknown extension");
            if (neg) off |= b; else on |= b;
            p->i++;
        }
        if (p->i >= p->n) return perr(p, "missing -, : or )");
        if (pk(p) == ')') {
            if (neg) return perr(p, "missing :");
            p->i++;
            if (!p->at_start || p->depth != 1)
                return perr(p, "global flags not at the start of the expression");
            *flp = fl | on;
            p->depth--;
            return -2;
        }
        p->i++;
        kid = parse_alt(p, (fl | on) & ~off);
        if (kid < 0 || close_paren(p) < 0) return -1;
        p->depth--;
        return kid;
    }
    }
}

static int parse_atom(P *p, int *fl)
{
    int c = pk(p), n, kind, mn, mx, gr;
    cp_t v;
    switch (c) {
    case '(':
        p->i++;
        n = parse_group(p, fl);
        if (n != -2) p->at_start = 0;
        return n;
    case '[':
        p->at_start = 0;
        p->i++;
        return parse_class(p, *fl);
    case '.':
        p->at_start = 0;
        p->i++;
        return newnode(p, N_ANY, *fl);
    case '^':
        p->at_start = 0;
        p->i++;
        return newnode(p, N_BOL, *fl);
    case '$':
        p->at_start = 0;
        p->i++;
        return newnode(p, N_EOL, *fl);
    case '*': case '+': case '?':
        return perr(p, "nothing to repeat");
    case '{': {
        size_t save = p->i;
        int q = parse_quant(p, &mn, &mx, &gr);
        if (q < 0) return -1;
        if (q > 0) { p->i = save; return perr(p, "nothing to repeat"); }
        break;
    }
    case '\\':
        p->at_start = 0;
        p->i++;
        kind = parse_escape(p, 0, &v);
        if (kind < 0) return -1;
        if (kind == E_LIT) break;
        if (kind == E_ASSERT) return newnode(p, (int)v, *fl);
        if (kind == E_BREF) {
            if (lb_check(p, (int)v) < 0) return -1;
            n = newnode(p, N_BREF, *fl);
            if (n >= 0) p->nd[n].a = (int)v;
            return n;
        }
        /* builtin class outside brackets */
        {
            wclass *k;
            if (p->ncl == p->clcap) {
                int nc = p->clcap ? p->clcap * 2 : 8;
                void *t = xrealloc(p->cl, (size_t)nc * sizeof(wclass));
                if (!t) return perr(p, "out of memory");
                p->cl = (wclass *)t;
                p->clcap = nc;
            }
            k = &p->cl[p->ncl];
            memset(k, 0, sizeof *k);
            k->bits = (int)v;
            cl_finish(k, 0);
            n = newnode(p, N_CLASS, *fl);
            if (n >= 0) p->nd[n].a = p->ncl++;
            return n;
        }
    }
    p->at_start = 0;
    if (c != '\\') v = getcp(p);
    n = newnode(p, N_CHAR, *fl);
    if (n >= 0) p->nd[n].a = (int)v;
    return n;
}

static int parse_seq(P *p, int *fl)
{
    int cat = newnode(p, N_CAT, *fl), a, q, mn, mx, gr, t, r, grp;
    if (cat < 0) return -1;
    for (;;) {
        skipws(p, *fl);
        if (p->i >= p->n || pk(p) == '|' || pk(p) == ')') break;
        grp = pk(p) == '(';
        a = parse_atom(p, fl);
        if (a == -1) return -1;
        if (a == -2) continue;
        skipws(p, *fl);
        q = parse_quant(p, &mn, &mx, &gr);
        if (q < 0) return -1;
        if (q > 0) {
            int poss = 0, d1, d2, d3;
            size_t save;
            t = p->nd[a].type;
            if (!grp && t >= N_BOL && t <= N_NWORDB) return perr(p, "nothing to repeat");
            if (gr && pk(p) == '+') { poss = 1; p->i++; } /* X*+ == (?>X*) */
            skipws(p, *fl);
            save = p->i;
            r = parse_quant(p, &d1, &d2, &d3);
            if (r < 0) return -1;
            if (r > 0) { p->i = save; return perr(p, "multiple repeat"); }
            r = newnode(p, N_REP, *fl);
            if (r < 0) return -1;
            p->nd[r].a = mn;
            p->nd[r].b = mx;
            p->nd[r].c = gr;
            p->nd[r].kid = a;
            a = r;
            if (poss) {
                r = newnode(p, N_LOOK, *fl);
                if (r < 0) return -1;
                p->nd[r].a = 4;
                p->nd[r].kid = a;
                a = r;
            }
        }
        addkid(p, cat, a);
    }
    /* unwrap single-item sequences so (?:x)* can use the fast repeat */
    if (p->nd[cat].kid >= 0 && p->nd[cat].kid == p->nd[cat].last) return p->nd[cat].kid;
    return cat;
}

/* a|b|[cd] -> [abcd] (like Python's optimizer): one class, no choice points. */
static int merge_alt(P *p, int alt)
{
    int k, idx, nd, fl = p->nd[alt].fl & WRE_ICASE;
    wclass *c;
    for (k = p->nd[alt].kid; k >= 0; k = p->nd[k].next) {
        node *x = &p->nd[k];
        if ((x->fl & WRE_ICASE) != fl) return alt;
        if (x->type == N_CLASS ? p->cl[x->a].neg : x->type != N_CHAR) return alt;
    }
    if (p->ncl == p->clcap) {
        int ncap = p->clcap ? p->clcap * 2 : 8;
        void *t = xrealloc(p->cl, (size_t)ncap * sizeof(wclass));
        if (!t) return perr(p, "out of memory");
        p->cl = (wclass *)t;
        p->clcap = ncap;
    }
    idx = p->ncl++;
    c = &p->cl[idx];
    memset(c, 0, sizeof *c);
    for (k = p->nd[alt].kid; k >= 0; k = p->nd[k].next) {
        node *x = &p->nd[k];
        if (x->type == N_CHAR) {
            if (cl_add(p, &p->cl[idx], x->a, x->a) < 0) return -1;
        } else {
            wclass *o = &p->cl[x->a];
            int i;
            p->cl[idx].bits |= o->bits;
            for (i = 0; i < o->nr; i++)
                if (cl_add(p, &p->cl[idx], o->r[2 * i], o->r[2 * i + 1]) < 0) return -1;
        }
    }
    cl_finish(&p->cl[idx], fl);
    nd = newnode(p, N_CLASS, p->nd[alt].fl);
    if (nd >= 0) p->nd[nd].a = idx;
    return nd;
}

static int parse_alt(P *p, int fl)
{
    int nm = p->no_merge, first, alt;
    p->no_merge = 0;
    first = parse_seq(p, &fl);
    if (first < 0) return -1;
    if (pk(p) != '|') return first;
    alt = newnode(p, N_ALT, fl);
    if (alt < 0) return -1;
    addkid(p, alt, first);
    while (pk(p) == '|') {
        int s;
        p->i++;
        s = parse_seq(p, &fl);
        if (s < 0) return -1;
        addkid(p, alt, s);
    }
    return nm ? alt : merge_alt(p, alt);
}

/* ------------------------------------------------------------- codegen */

static int emit(P *p, int op, int fl, int x, int y, int z)
{
    inst *in;
    if (p->failed) return -1;
    if (p->np >= WRE_MAX_PROG) return perr(p, "pattern too large");
    if (p->np == p->pcap) {
        int nc = p->pcap ? p->pcap * 2 : 64;
        void *t = xrealloc(p->prog, (size_t)nc * sizeof(inst));
        if (!t) return perr(p, "out of memory");
        p->prog = (inst *)t;
        p->pcap = nc;
    }
    in = &p->prog[p->np];
    in->op = (unsigned char)op;
    in->fl = (unsigned char)fl;
    in->x = x;
    in->y = y;
    in->z = z;
    return p->np++;
}

static void gen(P *p, int n)
{
    node *x;
    int k, i;
    if (p->failed) return;
    x = &p->nd[n];
    switch (x->type) {
    case N_EMPTY: break;
    case N_CHAR: emit(p, I_CHAR, (x->fl & WRE_ICASE) != 0, x->a, 0, 0); break;
    case N_ANY: emit(p, I_ANY, (x->fl & WRE_DOTALL) != 0, 0, 0, 0); break;
    case N_CLASS: emit(p, I_CLASS, 0, x->a, 0, 0); break;
    case N_BOL: emit(p, I_BOL, (x->fl & WRE_MULTILINE) != 0, 0, 0, 0); break;
    case N_EOL: emit(p, I_EOL, (x->fl & WRE_MULTILINE) != 0, 0, 0, 0); break;
    case N_SBEG: emit(p, I_SBEG, 0, 0, 0, 0); break;
    case N_SEND: emit(p, I_SEND, 0, 0, 0, 0); break;
    case N_WORDB: emit(p, I_WORDB, 0, 0, 0, 0); break;
    case N_NWORDB: emit(p, I_NWORDB, 0, 0, 0, 0); break;
    case N_BREF: emit(p, I_BREF, (x->fl & WRE_ICASE) != 0, x->a, 0, 0); break;
    case N_GROUP:
        emit(p, I_SAVE, 0, 2 * x->a, 0, 0);
        gen(p, x->kid);
        emit(p, I_SAVE, 0, 2 * x->a + 1, 0, 0);
        break;
    case N_CAT:
        for (k = x->kid; k >= 0; k = p->nd[k].next) gen(p, k);
        break;
    case N_ALT: {
        int chain = -1, sp, j;
        for (k = x->kid; k >= 0; k = p->nd[k].next) {
            if (p->nd[k].next < 0) { gen(p, k); break; }
            sp = emit(p, I_SPLIT, 0, p->np + 1, 0, 0);
            gen(p, k);
            j = emit(p, I_JMP, 0, chain, 0, 0);
            if (p->failed) return;
            chain = j;
            p->prog[sp].y = p->np;
        }
        if (p->failed) return;
        while (chain >= 0) {
            j = p->prog[chain].x;
            p->prog[chain].x = p->np;
            chain = j;
        }
        break;
    }
    case N_COND: {
        int cp = emit(p, I_COND, 0, x->a, 0, 0), j;
        gen(p, x->kid);
        j = emit(p, I_JMP, 0, 0, 0, 0);
        if (p->failed) return;
        p->prog[cp].y = p->np;
        if (x->b >= 0) gen(p, x->b);
        if (!p->failed) p->prog[j].x = p->np;
        break;
    }
    case N_LOOK: {
        int lp = emit(p, I_LOOK, x->a, 0, x->b, 0);
        gen(p, x->kid);
        emit(p, I_MATCH, 0, 0, 0, 0);
        if (!p->failed) p->prog[lp].z = p->np;
        break;
    }
    case N_REP: {
        int mn = x->a, mx = x->b, gr = x->c, kid = x->kid, kt = p->nd[kid].type;
        int chk, r = -1, l0, l1, sp;
        if (kt >= N_CHAR && kt <= N_CLASS) {
            emit(p, I_SREP, gr, mn, mx, 0);
            gen(p, kid);
            break;
        }
        for (i = 0; i < mn && !p->failed; i++) gen(p, kid);
        chk = !minw(p, kid);
        if (chk) r = p->nregs++;
        if (mx < 0) {
            l0 = emit(p, I_SPLIT, 0, 0, 0, 0);
            l1 = p->np;
            if (chk) emit(p, I_MARK, 0, r, 0, 0);
            gen(p, kid);
            if (chk) emit(p, I_CHK, 0, r, l0, p->np + 1);
            else emit(p, I_JMP, 0, l0, 0, 0);
            if (p->failed) return;
            p->prog[l0].x = gr ? l1 : p->np;
            p->prog[l0].y = gr ? p->np : l1;
        } else {
            /* optional copies; SPLIT.z / CHK.z chain to the common end */
            int chain = -1, end, nx;
            for (i = mn; i < mx && !p->failed; i++) {
                sp = emit(p, I_SPLIT, gr, 0, 0, chain);
                if (sp < 0) return;
                chain = sp;
                if (chk) emit(p, I_MARK, 0, r, 0, 0);
                gen(p, kid);
                if (chk) {
                    int c2 = emit(p, I_CHK, 1, r, p->np + 1, chain);
                    if (c2 >= 0) chain = c2;
                }
            }
            if (p->failed) return;
            end = p->np;
            while (chain >= 0) {
                inst *in = &p->prog[chain];
                nx = in->z;
                if (in->op == I_SPLIT) {
                    in->x = in->fl ? chain + 1 : end;
                    in->y = in->fl ? end : chain + 1;
                    in->z = 0;
                    in->fl = 0;
                } else in->z = end;
                chain = nx;
            }
        }
        break;
    }
    }
}

/* -------------------------------------------------------------- public */

static char *dupstr(const char *s)
{
    size_t L = strlen(s);
    char *d = (char *)malloc(L + 1);
    if (d) memcpy(d, s, L + 1);
    return d;
}

void wre_free(wre *re)
{
    int i;
    if (!re) return;
    for (i = 0; i < re->ncl; i++) free(re->cl[i].r);
    if (re->gname)
        for (i = 0; i <= re->ngroups; i++) free(re->gname[i]);
    free(re->gname);
    free(re->cl);
    free(re->prog);
    free(re);
}

wre *wre_compile(const char *pat, size_t len, int flags, char **err)
{
    P p;
    int root, i;
    wre *re;
    char tmp[4];
    memset(&p, 0, sizeof p);
    p.s = (const unsigned char *)(pat ? pat : "");
    p.n = pat ? len : 0;
    p.at_start = 1;
    p.lb_groups = -1;
    p.gcap = 16;
    p.gname = (char **)calloc((size_t)p.gcap, sizeof(char *));
    p.gclosed = (unsigned char *)calloc((size_t)p.gcap, 1);
    p.gnode = (int *)calloc((size_t)p.gcap, sizeof(int));
    if (!p.gname || !p.gclosed || !p.gnode) perr(&p, "out of memory");
    if (err) *err = NULL;
    root = p.failed ? -1 : parse_alt(&p, flags);
    if (root >= 0 && p.i < p.n) perr(&p, "unbalanced parenthesis");
    for (i = 0; !p.failed && i < p.nn; i++)
        if (p.nd[i].type == N_COND && p.nd[i].a > p.ngroups) perr(&p, "invalid group reference");
    if (!p.failed) {
        gen(&p, root);
        emit(&p, I_MATCH, 0, 0, 0, 0);
    }
    free(p.nd);
    free(p.gclosed);
    free(p.gnode);
    re = p.failed ? NULL : (wre *)calloc(1, sizeof(wre));
    if (!re) {
        if (!p.failed) perr(&p, "out of memory");
        if (err) *err = dupstr(p.err);
        for (i = 0; i < p.ncl; i++) free(p.cl[i].r);
        free(p.cl);
        free(p.prog);
        if (p.gname)
            for (i = 0; i <= p.ngroups && i < p.gcap; i++) free(p.gname[i]);
        free(p.gname);
        return NULL;
    }
    re->prog = p.prog;
    re->nprog = p.np;
    re->cl = p.cl;
    re->ncl = p.ncl;
    re->ngroups = p.ngroups;
    re->nregs = p.nregs;
    re->gname = p.gname;
    /* search helpers */
    re->firstbyte = -1;
    {
        const inst *in = &re->prog[0];
        if (in->op == I_SREP && in->x > 0) in++;
        if (in->op == I_CHAR && !(in->fl && in->x < 128 && swapcase(in->x) != in->x) &&
            in->x < 0x110000) {
            u8enc(in->x, tmp);
            re->firstbyte = (unsigned char)tmp[0];
        }
        in = &re->prog[0];
        re->anchored = in->op == I_SBEG || (in->op == I_BOL && !in->fl);
    }
    return re;
}

int wre_ngroups(const wre *re) { return re ? re->ngroups : 0; }

int wre_group_index(const wre *re, const char *name)
{
    int g;
    if (!re || !name) return -1;
    for (g = 1; g <= re->ngroups; g++)
        if (re->gname[g] && strcmp(re->gname[g], name) == 0) return g;
    return -1;
}

/* ------------------------------------------------------------- matcher */

enum { B_BR, B_CAP, B_REG, B_GR, B_LZ };

typedef struct {
    int k, pc;
    size_t pos;
    ptrdiff_t v;
} bt;

typedef struct {
    const wre *re;
    const unsigned char *s;
    size_t n;
    ptrdiff_t *caps, *regs;
    int ncaps;
    long long steps, limit;
} M;

static int match1(const wre *re, const inst *a, const unsigned char *s, size_t n,
                  size_t pos, size_t *np)
{
    cp_t c;
    int l;
    if (pos >= n) return 0;
    if (s[pos] < 0x80) {
        c = s[pos];
        l = 1;
    } else l = u8dec(s, n, pos, &c);
    switch (a->op) {
    case I_CHAR:
        if (c != a->x && !(a->fl && c < 128 && a->x < 128 && lower(c) == lower(a->x)))
            return 0;
        break;
    case I_ANY:
        if (c == '\n' && !a->fl) return 0;
        break;
    default:
        if (!cl_has(&re->cl[a->x], c)) return 0;
        break;
    }
    *np = pos + (size_t)l;
    return 1;
}

static int wordat(const unsigned char *s, size_t n, size_t pos)
{
    return pos < n && is_w(s[pos]);
}

static int push(bt **st, size_t *sn, size_t *sc, int k, int pc, size_t pos, ptrdiff_t v)
{
    bt *b;
    if (*sn == *sc) {
        size_t nc = *sc ? *sc * 2 : 64;
        void *t = realloc(*st, nc * sizeof(bt));
        if (!t) return -1;
        *st = (bt *)t;
        *sc = nc;
    }
    b = &(*st)[(*sn)++];
    b->k = k;
    b->pc = pc;
    b->pos = pos;
    b->v = v;
    return 0;
}

#define PUSH(k_, pc_, pos_, v_) \
    do { if (push(&st, &sn, &sc, k_, pc_, pos_, v_) < 0) { r = -1; goto out; } } while (0)

static int run(M *m, int pc, size_t pos, int need_end, size_t *endp)
{
    const inst *prog = m->re->prog, *in;
    const unsigned char *s = m->s;
    size_t n = m->n, np;
    bt *st = NULL;
    size_t sn = 0, sc = 0;
    int r = 0;
    for (;;) {
        if (++m->steps > m->limit) { r = -1; goto out; }
        in = &prog[pc];
        switch (in->op) {
        case I_CHAR:
            if (pos < n && in->x < 128 && !in->fl) {
                if (s[pos] != (unsigned char)in->x) goto fail;
                pos++;
                pc++;
                continue;
            }
            /* fallthrough */
        case I_ANY:
        case I_CLASS:
            if (!match1(m->re, in, s, n, pos, &np)) goto fail;
            pos = np;
            pc++;
            continue;
        case I_BOL:
            if (pos == 0 || (in->fl && s[pos - 1] == '\n')) { pc++; continue; }
            goto fail;
        case I_EOL:
            if (pos == n || (s[pos] == '\n' && (in->fl || pos + 1 == n))) { pc++; continue; }
            goto fail;
        case I_SBEG:
            if (pos == 0) { pc++; continue; }
            goto fail;
        case I_SEND:
            if (pos == n) { pc++; continue; }
            goto fail;
        case I_WORDB:
        case I_NWORDB: {
            int b = (pos > 0 && is_w(s[pos - 1])) != wordat(s, n, pos);
            /* Python quirk: \B never matches in an empty string */
            if (b == (in->op == I_WORDB) && n > 0) { pc++; continue; }
            goto fail;
        }
        case I_SPLIT:
            PUSH(B_BR, in->y, pos, 0);
            pc = in->x;
            continue;
        case I_JMP:
            pc = in->x;
            continue;
        case I_SAVE:
            PUSH(B_CAP, in->x, 0, m->caps[in->x]);
            m->caps[in->x] = (ptrdiff_t)pos;
            pc++;
            continue;
        case I_MARK:
            PUSH(B_REG, in->x, 0, m->regs[in->x]);
            m->regs[in->x] = (ptrdiff_t)pos;
            pc++;
            continue;
        case I_CHK:
            pc = (ptrdiff_t)pos != m->regs[in->x] ? in->y : in->z;
            continue;
        case I_SREP: {
            const inst *a = in + 1;
            long cnt = 0, mx = in->y;
            size_t p0;
            while (cnt < in->x) {
                if (!match1(m->re, a, s, n, pos, &np)) goto fail;
                pos = np;
                cnt++;
            }
            if (in->fl) { /* greedy */
                p0 = pos;
                if (a->op == I_CHAR && a->x < 128 && !a->fl) {
                    unsigned char ch = (unsigned char)a->x;
                    while ((mx < 0 || cnt < mx) && pos < n && s[pos] == ch) pos++, cnt++;
                } else {
                    while ((mx < 0 || cnt < mx) && match1(m->re, a, s, n, pos, &np))
                        pos = np, cnt++;
                }
                m->steps += (long long)((pos - p0) >> 2);
                if (pos > p0) PUSH(B_GR, pc + 2, pos, (ptrdiff_t)p0);
            } else if (mx < 0 || cnt < mx) {
                PUSH(B_LZ, pc + 2, pos, mx < 0 ? -1 : (ptrdiff_t)(mx - cnt));
            }
            pc += 2;
            continue;
        }
        case I_BREF: {
            ptrdiff_t a = m->caps[2 * in->x], b = m->caps[2 * in->x + 1];
            size_t L, i;
            if (a < 0 || b < 0) goto fail;
            L = (size_t)(b - a);
            if (n - pos < L) goto fail;
            if (in->fl) {
                for (i = 0; i < L; i++)
                    if (lower(s[(size_t)a + i]) != lower(s[pos + i])) goto fail;
            } else if (memcmp(s + a, s + pos, L) != 0) goto fail;
            pos += L;
            pc++;
            continue;
        }
        case I_LOOK: {
            int kind = in->fl, rr, i;
            size_t q = pos, e = 0;
            ptrdiff_t *save;
            if (kind == 2 || kind == 3) {
                for (i = 0; i < in->y; i++) {
                    if (q == 0) break;
                    q = u8back(s, q, 0);
                }
                if (i < in->y) {
                    if (kind == 3) { pc = in->z; continue; }
                    goto fail;
                }
            }
            save = (ptrdiff_t *)malloc((size_t)m->ncaps * sizeof(ptrdiff_t));
            if (!save) { r = -1; goto out; }
            memcpy(save, m->caps, (size_t)m->ncaps * sizeof(ptrdiff_t));
            rr = run(m, pc + 1, q, 0, &e);
            if (rr < 0) { free(save); r = -1; goto out; }
            if (rr && (kind == 2 || kind == 3) && e != pos) rr = 0;
            if (kind == 0 || kind == 2 || kind == 4) {
                if (!rr) {
                    memcpy(m->caps, save, (size_t)m->ncaps * sizeof(ptrdiff_t));
                    free(save);
                    goto fail;
                }
                for (i = 0; i < m->ncaps; i++)
                    if (save[i] != m->caps[i] &&
                        push(&st, &sn, &sc, B_CAP, i, 0, save[i]) < 0) {
                        free(save);
                        r = -1;
                        goto out;
                    }
                free(save);
                if (kind == 4) pos = e;
            } else {
                memcpy(m->caps, save, (size_t)m->ncaps * sizeof(ptrdiff_t));
                free(save);
                if (rr) goto fail;
            }
            pc = in->z;
            continue;
        }
        case I_COND:
            if (in->x <= m->re->ngroups && m->caps[2 * in->x + 1] >= 0) pc++;
            else pc = in->y;
            continue;
        case I_MATCH:
            if (need_end && pos != n) goto fail;
            *endp = pos;
            r = 1;
            goto out;
        }
    fail:
        for (;;) {
            bt *b;
            if (sn == 0) { r = 0; goto out; }
            b = &st[--sn];
            if (b->k == B_CAP) { m->caps[b->pc] = b->v; continue; }
            if (b->k == B_REG) { m->regs[b->pc] = b->v; continue; }
            if (++m->steps > m->limit) { r = -1; goto out; }
            if (b->k == B_BR) { pc = b->pc; pos = b->pos; break; }
            if (b->k == B_GR) {
                size_t q, lo = (size_t)b->v;
                const inst *nx = &prog[b->pc];
                if (nx->op == I_CHAR && nx->x < 128 && !nx->fl) {
                    /* next must be a literal ASCII byte: jump straight to the
                       previous position holding it (always a char boundary) */
                    unsigned char ch = (unsigned char)nx->x;
                    q = b->pos;
                    while (q > lo && s[--q] != ch) {}
                    m->steps += (long long)((b->pos - q) >> 4);
                    if (s[q] != ch) continue;
                } else
                    q = u8back(s, b->pos, lo);
                pc = b->pc;
                pos = q;
                if (q > lo) { b->pos = q; sn++; }
                break;
            }
            /* B_LZ: take one more */
            if (!match1(m->re, &prog[b->pc - 1], s, n, b->pos, &np)) continue;
            pc = b->pc;
            pos = np;
            if (b->v != 1) {
                b->pos = np;
                if (b->v > 0) b->v--;
                sn++;
            }
            break;
        }
    }
out:
    free(st);
    return r;
}

int wre_exec(const wre *re, const char *str, size_t len, size_t start, int mode,
             ptrdiff_t *caps)
{
    M m;
    size_t p = start, e = 0;
    const unsigned char *s = (const unsigned char *)(str ? str : "");
    int i, r = 0, nc = 2 * (re->ngroups + 1);
    for (i = 0; i < nc; i++) caps[i] = -1;
    if (!str) len = 0;
    if (start > len) return 0;
    m.re = re;
    m.s = s;
    m.n = len;
    m.caps = caps;
    m.ncaps = nc;
    m.steps = 0;
    m.limit = WRE_STEP_LIMIT + WRE_STEP_PER_BYTE * (long long)(len - start);
    m.regs = NULL;
    if (re->nregs) {
        m.regs = (ptrdiff_t *)malloc((size_t)re->nregs * sizeof(ptrdiff_t));
        if (!m.regs) return -1;
        for (i = 0; i < re->nregs; i++) m.regs[i] = -1;
    }
    for (;;) {
        if (mode == 0 && re->firstbyte >= 0) {
            const void *f = p < len ? memchr(s + p, re->firstbyte, len - p) : NULL;
            if (!f) { r = 0; break; }
            p = (size_t)((const unsigned char *)f - s);
        }
        if (mode == 0 && re->anchored && p > 0) { r = 0; break; }
        r = run(&m, 0, p, mode == 2, &e);
        if (r) break;
        if (mode != 0 || p >= len) break;
        {
            cp_t dummy;
            p += (size_t)u8dec(s, len, p, &dummy);
        }
    }
    if (r == 1) {
        caps[0] = (ptrdiff_t)p;
        caps[1] = (ptrdiff_t)e;
    } else
        for (i = 0; i < nc; i++) caps[i] = -1;
    free(m.regs);
    return r;
}
