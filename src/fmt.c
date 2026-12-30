/* fmt.c — source formatter for WakaWaka (`waka fmt`).
 *
 * Re-prints a parsed program in the canonical style while preserving every
 * comment, single blank lines between statements/members, the spelling of
 * literals that round-trip (hex numbers, raw strings, escapes), decorators
 * with arguments, modifiers, labels and generic headers.  Details the AST
 * does not keep (decorator arguments, `pub`, type-parameter bounds, generic
 * arguments in headers, qualified pattern names ...) are recovered from a
 * light token scan of the original source.  As a final safety net the output
 * is re-parsed and compared with the input AST and comment set; if anything
 * differs the formatter refuses (returns -1) rather than emit changed code.
 */
#include "waka.h"
#include <ctype.h>
#include <math.h>

#define FMT_WIDTH 100

/* ═══════════════════════════ source tokens ════════════════════════════ */
enum { FT_ID = 1000, FT_NUM, FT_STR, FT_RAW, FT_AT };
typedef struct FTok { int kind; size_t s, e; int line; } FTok;

typedef struct Cm {
    size_t off;
    int line, own, depth, used;
    const char *text;
} Cm;

typedef struct TrRec { size_t off; int sline, scol, kind; } TrRec;

typedef struct F {
    const char *src; size_t len;
    size_t *ls; int nls;                /* line start offsets */
    FTok *tk; int nt, ct;               /* tokens */
    int *mt;                            /* matching bracket index */
    int *dp;                            /* bracket depth before token */
    Cm *cm; int ncm, ci;                /* comments (source order) and release cursor */
    SB *o;
    int ind, col, bol;
    int trial;                          /* measuring: no comments, nested lists stay flat */
    int inl;                            /* inside an interpolation: everything on one line */
    int fstr;                           /* positions may be unreliable (inside f-string) */
    int blockstart;                     /* suppress a blank line before the next item */
    int last_cline;                     /* source line of the last own-line comment emitted */
    int in_cont;                        /* continuation indent active */
    size_t lc_at;                       /* output offset just after the last `//` comment */
    size_t own_nl;                      /* output offset of the newline ending the last comment-only line */
    int *pend; int npend, cpend;        /* trailing comments waiting for end of line */
    int *after; int nafter, cafter;     /* own-line comments waiting for end of line */
    SB *main;                           /* the real output buffer */
    TrRec *tr; int ntr, ctr;            /* trailing comments written (for alignment) */
} F;

static int is_idc(int c) { return isalnum(c) || c == '_' || c >= 0x80; }
static int is_ids(int c) { return isalpha(c) || c == '_' || c >= 0x80; }

static void tpush(F *f, int kind, size_t s, size_t e, int line) {
    if (f->nt == f->ct) {
        f->ct = f->ct ? f->ct * 2 : 1024;
        f->tk = (FTok *)realloc(f->tk, sizeof(FTok) * (size_t)f->ct);
    }
    f->tk[f->nt].kind = kind; f->tk[f->nt].s = s; f->tk[f->nt].e = e; f->tk[f->nt].line = line;
    f->nt++;
}

/* skip an interpolation body starting after '{'; returns index of the closing '}' (or n) */
static size_t skip_interp(const char *s, size_t i, size_t n, int *line) {
    int depth = 1;
    while (i < n) {
        int c = (unsigned char)s[i];
        if (c == '\\' && i + 1 < n && s[i + 1] == '"') {
            i += 2;
            while (i < n && !(s[i] == '\\' && i + 1 < n && s[i + 1] == '"') && s[i] != '"') { if (s[i] == '\n') (*line)++; i++; }
            if (i < n && s[i] == '\\') i += 2;
            continue;
        }
        if (c == '"') {
            i++;
            while (i < n && s[i] != '"') { if (s[i] == '\\') i++; if (i < n && s[i] == '\n') (*line)++; if (i < n) i++; }
            if (i < n) i++;
            continue;
        }
        if (c == '\n') (*line)++;
        if (c == '{') depth++;
        else if (c == '}') { if (--depth == 0) return i; }
        i++;
    }
    return n;
}

static size_t skip_ws_comments(const char *s, size_t i, size_t n, int *line) {
    for (;;) {
        if (i >= n) return i;
        if (s[i] == '\n') { (*line)++; i++; continue; }
        if (s[i] == ' ' || s[i] == '\t' || s[i] == '\r') { i++; continue; }
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '/') { while (i < n && s[i] != '\n') i++; continue; }
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            while (i < n && !(s[i] == '*' && i + 1 < n && s[i + 1] == '/')) { if (s[i] == '\n') (*line)++; i++; }
            if (i < n) i += 2;
            continue;
        }
        return i;
    }
}

static size_t scan_number(const char *s, size_t i, size_t n) {
    if (s[i] == '0' && i + 1 < n && strchr("xXbBoO", s[i + 1]) && s[i + 1]) {
        i += 2;
        while (i < n && (isxdigit((unsigned char)s[i]) || s[i] == '_')) i++;
        return i;
    }
    while (i < n && (isdigit((unsigned char)s[i]) || s[i] == '_')) i++;
    if (i + 1 < n && s[i] == '.' && isdigit((unsigned char)s[i + 1])) {
        i++;
        while (i < n && (isdigit((unsigned char)s[i]) || s[i] == '_')) i++;
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        if (i + 1 < n && (isdigit((unsigned char)s[i + 1]) ||
                          ((s[i + 1] == '+' || s[i + 1] == '-') && i + 2 < n && isdigit((unsigned char)s[i + 2])))) {
            i++;
            if (s[i] == '+' || s[i] == '-') i++;
            while (i < n && isdigit((unsigned char)s[i])) i++;
        }
    }
    return i;
}

/* symbol token at s[i]: returns its length and kind */
static size_t scan_symbol(const char *s, size_t i, size_t n, int *kind) {
    int c = (unsigned char)s[i], d = i + 1 < n ? (unsigned char)s[i + 1] : 0, e = i + 2 < n ? (unsigned char)s[i + 2] : 0;
    switch (c) {
    case '+': if (d == '=') { *kind = TK_PLUSEQ; return 2; } *kind = TK_PLUS; return 1;
    case '-': if (d == '>') { *kind = TK_ARROW; return 2; } if (d == '=') { *kind = TK_MINUSEQ; return 2; } *kind = TK_MINUS; return 1;
    case '*':
        if (d == '*') { if (e == '=') { *kind = TK_STARSTAREQ; return 3; } *kind = TK_STARSTAR; return 2; }
        if (d == '=') { *kind = TK_STAREQ; return 2; }
        *kind = TK_STAR; return 1;
    case '/': if (d == '=') { *kind = TK_SLASHEQ; return 2; } *kind = TK_SLASH; return 1;
    case '%': if (d == '=') { *kind = TK_PERCENTEQ; return 2; } *kind = TK_PERCENT; return 1;
    case '&': if (d == '&') { *kind = TK_AMPAMP; return 2; } if (d == '=') { *kind = TK_AMPEQ; return 2; } *kind = TK_AMP; return 1;
    case '|':
        if (d == '|') { *kind = TK_PIPEPIPE; return 2; }
        if (d == '>') { *kind = TK_PIPEGT; return 2; }
        if (d == '=') { *kind = TK_PIPEEQ; return 2; }
        *kind = TK_PIPE; return 1;
    case '^': if (d == '=') { *kind = TK_CARETEQ; return 2; } *kind = TK_CARET; return 1;
    case '~': *kind = TK_TILDE; return 1;
    case '<':
        if (d == '<') { if (e == '=') { *kind = TK_LSHIFTEQ; return 3; } *kind = TK_LSHIFT; return 2; }
        if (d == '-') { *kind = TK_CHANOP; return 2; }
        if (d == '=') { *kind = TK_LTEQ; return 2; }
        *kind = TK_LT; return 1;
    case '>':
        if (d == '>') { if (e == '=') { *kind = TK_RSHIFTEQ; return 3; } *kind = TK_RSHIFT; return 2; }
        if (d == '=') { *kind = TK_GTEQ; return 2; }
        *kind = TK_GT; return 1;
    case '=':
        if (d == '=') { *kind = TK_EQEQ; return 2; }
        if (d == '>') { *kind = TK_FATARROW; return 2; }
        *kind = TK_EQ; return 1;
    case '!': if (d == '=') { *kind = TK_BANGEQ; return 2; } *kind = TK_BANG; return 1;
    case '?':
        if (d == '.') { *kind = TK_QDOT; return 2; }
        if (d == '?') { *kind = TK_QQ; return 2; }
        *kind = TK_QUESTION; return 1;
    case ':': if (d == ':') { *kind = TK_DCOLON; return 2; } *kind = TK_COLON; return 1;
    case ';': *kind = TK_SEMI; return 1;
    case ',': *kind = TK_COMMA; return 1;
    case '.':
        if (d == '.') { if (e == '=') { *kind = TK_DOTDOTEQ; return 3; } *kind = TK_DOTDOT; return 2; }
        *kind = TK_DOT; return 1;
    case '(': *kind = TK_LPAREN; return 1;
    case ')': *kind = TK_RPAREN; return 1;
    case '{': *kind = TK_LBRACE; return 1;
    case '}': *kind = TK_RBRACE; return 1;
    case '[': *kind = TK_LBRACKET; return 1;
    case ']': *kind = TK_RBRACKET; return 1;
    case '#': *kind = TK_HASH; return 1;
    default: *kind = 0; return 1;
    }
}

static size_t scan_template(const char *s, size_t i, size_t n, int *line) {
    /* s[i] is the opening backtick */
    i++;
    while (i < n && s[i] != '`') {
        if (s[i] == '\\' && i + 1 < n && (s[i + 1] == '`' || s[i + 1] == '{' || s[i + 1] == '}')) { i += 2; continue; }
        if (s[i] == '{') { i = skip_interp(s, i + 1, n, line); if (i < n) i++; continue; }
        if (s[i] == '\n') (*line)++;
        i++;
    }
    return i < n ? i + 1 : n;
}

static void lex_source(F *f) {
    const char *s = f->src;
    size_t n = f->len, i = 0;
    int line = 1;
    if (n >= 2 && s[0] == '#' && s[1] == '!') while (i < n && s[i] != '\n') i++;
    for (;;) {
        size_t st;
        int sl, c, d;
        i = skip_ws_comments(s, i, n, &line);
        if (i >= n) break;
        st = i; sl = line;
        c = (unsigned char)s[i];
        d = i + 1 < n ? (unsigned char)s[i + 1] : 0;
        if (isdigit(c) || (c == '.' && isdigit(d) && !(f->nt && f->tk[f->nt - 1].kind == TK_DOT))) {
            i = scan_number(s, i, n);
            tpush(f, FT_NUM, st, i, sl);
            continue;
        }
        if (c == '"' || ((c == 'r' || c == 'b') && d == '"')) {
            int raw = c == 'r';
            if (c != '"') i++;
            i++;
            while (i < n && s[i] != '"') {
                if (!raw && s[i] == '\\') { i++; if (i < n && s[i] == '\n') line++; if (i < n) i++; continue; }
                if (s[i] == '\n') line++;
                i++;
            }
            if (i < n) i++;
            tpush(f, FT_STR, st, i, sl);
            continue;
        }
        if (c == 'f' && d == '"') {
            i += 2;
            while (i < n && s[i] != '"') {
                if (s[i] == '{' && i + 1 < n && s[i + 1] == '{') { i += 2; continue; }
                if (s[i] == '}' && i + 1 < n && s[i + 1] == '}') { i += 2; continue; }
                if (s[i] == '{') { i = skip_interp(s, i + 1, n, &line); if (i < n) i++; continue; }
                if (s[i] == '\\') { i++; if (i < n && s[i] == '\n') line++; if (i < n) i++; continue; }
                if (s[i] == '\n') line++;
                i++;
            }
            if (i < n) i++;
            tpush(f, FT_STR, st, i, sl);
            continue;
        }
        if (c == '$' && d == '`') {
            i = scan_template(s, i + 1, n, &line);
            tpush(f, FT_STR, st, i, sl);
            continue;
        }
        if (c == '@') {
            size_t ns;
            i++;
            ns = i;
            while (i < n && is_idc((unsigned char)s[i])) i++;
            if (i - ns == 3 && !memcmp(s + ns, "sql", 3) && i < n && s[i] == '`') {
                i = scan_template(s, i, n, &line);
                tpush(f, FT_STR, st, i, sl);
                continue;
            }
            tpush(f, FT_AT, st, i, sl);
            continue;
        }
        if (is_ids(c)) {
            while (i < n && is_idc((unsigned char)s[i])) i++;
            tpush(f, FT_ID, st, i, sl);
            if (i - st == 7 && !memcmp(s + st, "pyblock", 7)) {
                size_t j = skip_ws_comments(s, i, n, &line);
                if (j < n && s[j] == '{') {
                    int depth = 1, rl = line;
                    size_t k = j + 1;
                    while (k < n) {
                        int ch = (unsigned char)s[k];
                        if (ch == '"' || ch == '\'') {
                            int q = ch;
                            if (k + 2 < n && s[k + 1] == q && s[k + 2] == q) {
                                k += 3;
                                while (k < n && !(s[k] == q && k + 2 < n && s[k + 1] == q && s[k + 2] == q)) { if (s[k] == '\n') line++; k++; }
                                if (k < n) k += 3;
                            } else {
                                k++;
                                while (k < n && s[k] != q && s[k] != '\n') { if (s[k] == '\\') k++; if (k < n) k++; }
                                if (k < n && s[k] == q) k++;
                            }
                            continue;
                        }
                        if (ch == '#') { while (k < n && s[k] != '\n') k++; continue; }
                        if (ch == '\n') line++;
                        if (ch == '{') depth++;
                        else if (ch == '}') { if (--depth == 0) break; }
                        k++;
                    }
                    if (k < n) k++;
                    tpush(f, FT_RAW, j, k, rl);
                    i = k;
                }
            }
            continue;
        }
        {
            int kind;
            size_t l = scan_symbol(s, i, n, &kind);
            i += l;
            tpush(f, kind, st, i, sl);
        }
    }
    /* bracket matching and depth */
    f->mt = (int *)malloc(sizeof(int) * (size_t)(f->nt + 1));
    f->dp = (int *)malloc(sizeof(int) * (size_t)(f->nt + 1));
    {
        int *stk = (int *)malloc(sizeof(int) * (size_t)(f->nt + 1)), sp = 0, k;
        for (k = 0; k < f->nt; k++) {
            int kd = f->tk[k].kind;
            f->mt[k] = -1;
            f->dp[k] = sp;
            if (kd == TK_LPAREN || kd == TK_LBRACKET || kd == TK_LBRACE) stk[sp++] = k;
            else if ((kd == TK_RPAREN || kd == TK_RBRACKET || kd == TK_RBRACE) && sp > 0) {
                int o = stk[--sp];
                f->mt[o] = k;
                f->mt[k] = o;
            }
        }
        f->dp[f->nt] = sp;
        free(stk);
    }
}

/* ── token / position helpers ── */
static size_t off_of(F *f, int line, int col) {
    size_t p;
    int k;
    if (line < 1 || line > f->nls || col < 1) return (size_t)-1;
    p = f->ls[line - 1];
    for (k = 1; k < col; k++) {
        if (p >= f->len || f->src[p] == '\n') return (size_t)-1;
        p++;
        while (p < f->len && ((unsigned char)f->src[p] & 0xC0) == 0x80) p++;
    }
    return p;
}
static size_t noff(F *f, Node *n) { return n ? off_of(f, n->line, n->col) : (size_t)-1; }
static int tok_at(F *f, size_t off) {
    int lo = 0, hi = f->nt - 1;
    if (off == (size_t)-1) return -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (f->tk[mid].s == off) return mid;
        if (f->tk[mid].s < off) lo = mid + 1; else hi = mid - 1;
    }
    return -1;
}
static int ntok(F *f, Node *n) { return f->fstr ? -1 : tok_at(f, noff(f, n)); }
static int tis(F *f, int k, const char *word) {
    size_t l = strlen(word);
    return k >= 0 && k < f->nt && f->tk[k].kind == FT_ID && f->tk[k].e - f->tk[k].s == l && !memcmp(f->src + f->tk[k].s, word, l);
}
static int tkind(F *f, int k) { return k >= 0 && k < f->nt ? f->tk[k].kind : -1; }
static int line_of(F *f, size_t off) {
    int lo = 0, hi = f->nls - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (f->ls[mid] <= off) lo = mid; else hi = mid - 1;
    }
    return lo + 1;
}
static int line_blank(F *f, int line) {
    size_t p;
    if (line < 1 || line > f->nls) return 0;
    for (p = f->ls[line - 1]; p < f->len && f->src[p] != '\n'; p++)
        if (f->src[p] != ' ' && f->src[p] != '\t' && f->src[p] != '\r') return 0;
    return 1;
}
/* the item starting at `off` begins its source line and the line before it is blank */
static int blank_before(F *f, size_t off) {
    int k, line;
    if (off == (size_t)-1 || off >= f->len) return 0;
    line = line_of(f, off);
    k = tok_at(f, off);
    if (k > 0 && f->tk[k - 1].line == line) return 0;
    if (f->last_cline == line) return 0;
    return line_blank(f, line - 1);
}
/* source text at offset begins with the given word (identifier boundary) */
static int word_at(F *f, size_t off, const char *w) {
    size_t l = strlen(w);
    if (off == (size_t)-1 || off + l > f->len) return 0;
    if (memcmp(f->src + off, w, l)) return 0;
    return off + l >= f->len || !is_idc((unsigned char)f->src[off + l]);
}

/* ═══════════════════════════ output ═══════════════════════════════════ */
static void out_raw(F *f, const char *s, size_t n) {
    size_t i;
    if (!n) return;
    if (f->bol) {
        int k;
        for (k = 0; k < f->ind * 4; k++) sb_putc(f->o, ' ');
        f->col = f->ind * 4;
        f->bol = 0;
    }
    sb_put(f->o, s, n);
    for (i = 0; i < n; i++) {
        if (s[i] == '\n') f->col = 0;
        else if (((unsigned char)s[i] & 0xC0) != 0x80) f->col++;
    }
}
static void W(F *f, const char *s) { out_raw(f, s, strlen(s)); }
static void WS(F *f, Sym *s) { out_raw(f, s->name, s->len); }
static int cur_col(F *f) { return f->bol ? f->ind * 4 : f->col; }

static int is_line_comment(const char *t) { return t[0] == '/' && t[1] == '/'; }

static void emit_comment_text(F *f, Cm *c) {
    W(f, c->text);
    if (is_line_comment(c->text)) f->lc_at = f->o->len;
}

static void blank(F *f) {
    SB *o = f->o;
    if (f->trial || f->blockstart || o->len == 0) return;
    if (o->len >= 2 && o->buf[o->len - 1] == '\n' && o->buf[o->len - 2] == '\n') return;
    if (o->buf[o->len - 1] != '\n') return;
    sb_putc(o, '\n');
}

static void emit_own(F *f, Cm *c) {
    if (!f->blockstart && line_blank(f, c->line - 1)) blank(f);
    emit_comment_text(f, c);
    f->own_nl = f->o->len;
    sb_putc(f->o, '\n');
    f->col = 0;
    f->bol = 1;
    f->blockstart = 0;
    f->last_cline = c->line;
}

static void tr_record(F *f, size_t off, Cm *c) {
    if (f->o != f->main) return;
    if (f->ntr == f->ctr) { f->ctr = f->ctr ? f->ctr * 2 : 64; f->tr = (TrRec *)realloc(f->tr, sizeof(TrRec) * (size_t)f->ctr); }
    f->tr[f->ntr].off = off;
    f->tr[f->ntr].kind = 0;
    f->tr[f->ntr].sline = c->line;
    f->tr[f->ntr].scol = (int)(c->off - f->ls[c->line - 1]) + 1;
    {
        /* source column in characters */
        size_t p = f->ls[c->line - 1];
        int col = 1;
        while (p < c->off) { p++; if (((unsigned char)f->src[p] & 0xC0) != 0x80) col++; }
        f->tr[f->ntr].scol = col;
    }
    f->ntr++;
}

/* record the output position of an arm's " =>" for alignment */
static void arrow_record(F *f, Node *arm) {
    int k, d, j, col;
    size_t p;
    if (f->o != f->main || f->fstr) return;
    k = tok_at(f, off_of(f, arm->a->line, arm->a->col));
    if (k < 0) return;
    d = f->dp[k];
    for (j = k; j < f->nt && j < k + 200; j++) {
        if (f->dp[j] < d) return;
        if (f->tk[j].kind == TK_FATARROW && f->dp[j] == d) break;
    }
    if (j >= f->nt || j >= k + 200) return;
    if (f->tk[j].line != f->tk[k].line) return;
    p = f->ls[f->tk[j].line - 1];
    col = 1;
    while (p < f->tk[j].s) { p++; if (((unsigned char)f->src[p] & 0xC0) != 0x80) col++; }
    if (f->ntr == f->ctr) { f->ctr = f->ctr ? f->ctr * 2 : 64; f->tr = (TrRec *)realloc(f->tr, sizeof(TrRec) * (size_t)f->ctr); }
    f->tr[f->ntr].off = f->o->len;
    f->tr[f->ntr].kind = 1;
    f->tr[f->ntr].sline = f->tk[j].line;
    f->tr[f->ntr].scol = col;
    f->ntr++;
}

static void attach_prev(F *f, Cm *c) {
    SB *o = f->o;
    if (o->len >= 2 && o->buf[o->len - 1] == '\n' && o->buf[o->len - 2] != '\n' && f->lc_at != o->len - 1 &&
        f->own_nl != o->len - 1) {
        o->len--;
        tr_record(f, o->len, c);
        sb_putc(o, ' ');
        sb_puts(o, c->text);
        if (is_line_comment(c->text)) f->lc_at = o->len;
        sb_putc(o, '\n');
        return;
    }
    emit_own(f, c);
}

static void ipush(int **arr, int *n, int *cap, int v) {
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 8; *arr = (int *)realloc(*arr, sizeof(int) * (size_t)*cap); }
    (*arr)[(*n)++] = v;
}

static void release_one(F *f, int idx) {
    Cm *c = &f->cm[idx];
    if (c->used) return;
    c->used = 1;
    if (c->own) {
        if (f->bol) emit_own(f, c);
        else ipush(&f->after, &f->nafter, &f->cafter, idx);
    } else {
        if (f->bol) attach_prev(f, c);
        else ipush(&f->pend, &f->npend, &f->cpend, idx);
    }
}
/* release comments located before source offset `upto` */
static void release(F *f, size_t upto) {
    if (f->trial || f->inl || upto == (size_t)-1) return;
    while (f->ci < f->ncm && f->cm[f->ci].off < upto) release_one(f, f->ci++);
}
/* release comments on lines before `line` */
static void release_line(F *f, int line) {
    if (f->trial || f->inl) return;
    while (f->ci < f->ncm && f->cm[f->ci].line < line) release_one(f, f->ci++);
}

static void nl(F *f) {
    int i, lc = 0;
    if (f->inl) { W(f, " "); return; }
    for (i = 0; i < f->npend; i++) {
        Cm *c = &f->cm[f->pend[i]];
        if (lc) { ipush(&f->after, &f->nafter, &f->cafter, f->pend[i]); continue; }
        if (!f->bol) { tr_record(f, f->o->len, c); W(f, " "); }
        emit_comment_text(f, c);
        if (is_line_comment(c->text)) lc = 1;
    }
    f->npend = 0;
    sb_putc(f->o, '\n');
    f->col = 0;
    f->bol = 1;
    if (f->nafter) {
        int n = f->nafter;
        f->nafter = 0;
        for (i = 0; i < n; i++) {
            Cm *c = &f->cm[f->after[i]];
            emit_comment_text(f, c);
            f->own_nl = f->o->len;
            sb_putc(f->o, '\n');
            f->col = 0;
            f->bol = 1;
        }
    }
}

/* ═══════════════════════════ literal spelling ═════════════════════════ */
static int hexv(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static void put_u8(SB *b, uint32_t cp) {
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
/* mirror of the lexer's escape decoding; returns new index */
static size_t dec_escape(const char *s, size_t i, size_t n, SB *b) {
    int e;
    if (s[i] != '\\') { sb_putc(b, s[i]); return i + 1; }
    i++;
    if (i >= n) { sb_putc(b, '\\'); return i; }
    e = (unsigned char)s[i++];
    switch (e) {
    case 'n': sb_putc(b, '\n'); break;
    case 't': sb_putc(b, '\t'); break;
    case 'r': sb_putc(b, '\r'); break;
    case '\\': sb_putc(b, '\\'); break;
    case '"': sb_putc(b, '"'); break;
    case '\'': sb_putc(b, '\''); break;
    case '0': sb_putc(b, '\0'); break;
    case 'a': sb_putc(b, '\a'); break;
    case 'b': sb_putc(b, '\b'); break;
    case 'e': sb_putc(b, 27); break;
    case '`': sb_putc(b, '`'); break;
    case '{': sb_putc(b, '{'); break;
    case '}': sb_putc(b, '}'); break;
    case '\n': break;
    case 'x': {
        int h1 = i < n ? hexv((unsigned char)s[i]) : -1, h2 = i + 1 < n ? hexv((unsigned char)s[i + 1]) : -1;
        if (h1 >= 0 && h2 >= 0) { i += 2; put_u8(b, (uint32_t)(h1 * 16 + h2)); }
        else { sb_putc(b, '\\'); sb_putc(b, 'x'); }
        break;
    }
    case 'u': {
        uint32_t cp = 0;
        int k = 0;
        if (i < n && s[i] == '{') {
            i++;
            while (i < n && hexv((unsigned char)s[i]) >= 0 && k < 8) { cp = cp * 16 + (uint32_t)hexv((unsigned char)s[i]); i++; k++; }
            if (i < n && s[i] == '}') i++;
            put_u8(b, cp);
        } else {
            size_t save = i;
            while (k < 4 && i < n && hexv((unsigned char)s[i]) >= 0) { cp = cp * 16 + (uint32_t)hexv((unsigned char)s[i]); i++; k++; }
            if (k == 4) put_u8(b, cp);
            else { i = save; sb_putc(b, '\\'); sb_putc(b, 'u'); }
        }
        break;
    }
    default: sb_putc(b, '\\'); put_u8(b, (uint32_t)e); break;
    }
    return i;
}

/* if the source spelling of the string literal at `off` decodes to exactly `lit`, return its end */
static size_t src_string_end(F *f, size_t off, Str *lit) {
    const char *s = f->src;
    size_t n = f->len, i = off, end = 0;
    int raw = 0, ok;
    SB b;
    if (off == (size_t)-1 || off >= n) return 0;
    if ((s[i] == 'r' || s[i] == 'b') && i + 1 < n && s[i + 1] == '"') { raw = s[i] == 'r'; i++; }
    if (s[i] != '"') return 0;
    i++;
    sb_init(&b);
    while (i < n && s[i] != '"') {
        if (raw) sb_putc(&b, s[i++]);
        else i = dec_escape(s, i, n, &b);
    }
    if (i < n) end = i + 1;
    ok = end && (int64_t)b.len == lit->len && (b.len == 0 || !memcmp(b.buf, lit->data, b.len));
    sb_free(&b);
    return ok ? end : 0;
}

static void esc_put(F *f, const char *s, size_t n, int fmode) {
    size_t i;
    SB b;
    sb_init(&b);
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '\\': sb_puts(&b, "\\\\"); break;
        case '"': sb_puts(&b, "\\\""); break;
        case '\n': sb_puts(&b, "\\n"); break;
        case '\t': sb_puts(&b, "\\t"); break;
        case '\r': sb_puts(&b, "\\r"); break;
        case '{': if (fmode) sb_puts(&b, "{{"); else sb_putc(&b, '{'); break;
        case '}': if (fmode) sb_puts(&b, "}}"); else sb_putc(&b, '}'); break;
        default:
            if (c < 0x20 || c == 0x7f) sb_printf(&b, "\\x%02x", c);
            else sb_putc(&b, (char)c);
        }
    }
    out_raw(f, b.buf ? b.buf : "", b.len);
    sb_free(&b);
}

static void pstring(F *f, Node *n) {
    Str *s = AS_STR(n->lit);
    size_t off = noff(f, n), end = src_string_end(f, off, s);
    if (end && !(f->inl && memchr(f->src + off, '\n', end - off))) { out_raw(f, f->src + off, end - off); return; }
    W(f, "\"");
    esc_put(f, s->data, (size_t)s->len, 0);
    W(f, "\"");
}

/* parse a number spelling the same way the lexer does; 1 if it equals the node literal */
static int num_matches(const char *t, size_t l, Node *n, int neg) {
    char buf[160];
    size_t bl = 0, i;
    int isf = 0;
    if (l == 0 || l >= sizeof buf) return 0;
    if (l > 2 && t[0] == '0' && strchr("xXbBoO", t[1])) {
        uint64_t v = 0;
        int base = (t[1] == 'x' || t[1] == 'X') ? 16 : (t[1] == 'b' || t[1] == 'B') ? 2 : 8;
        for (i = 2; i < l; i++) {
            int d;
            if (t[i] == '_') continue;
            d = hexv((unsigned char)t[i]);
            if (d < 0 || d >= base) return 0;
            v = v * (uint64_t)base + (uint64_t)d;
        }
        if (n->kind != N_INT) return 0;
        return (int64_t)(neg ? (uint64_t)0 - v : v) == n->lit.u.i;
    }
    for (i = 0; i < l; i++) {
        if (t[i] == '_') continue;
        if (t[i] == '.' || t[i] == 'e' || t[i] == 'E') isf = 1;
        buf[bl++] = t[i];
    }
    buf[bl] = 0;
    if (isf) {
        double d = strtod(buf, NULL);
        if (neg) d = -d;
        return n->kind == N_FLOAT && memcmp(&d, &n->lit.u.f, sizeof d) == 0;
    } else {
        long long v = strtoll(buf, NULL, 10);
        if (neg) v = -v;
        return n->kind == N_INT && (int64_t)v == n->lit.u.i;
    }
}

static void pnumber(F *f, Node *n) {
    size_t off = noff(f, n);
    if (off != (size_t)-1 && off < f->len) {
        const char *s = f->src;
        size_t i = off;
        int neg = 0;
        if (s[i] == '-') {
            neg = 1;
            i++;
            while (i < f->len && (s[i] == ' ' || s[i] == '\t')) i++;
        }
        if (i < f->len && (isdigit((unsigned char)s[i]) || (s[i] == '.' && i + 1 < f->len && isdigit((unsigned char)s[i + 1])))) {
            size_t e = scan_number(s, i, f->len);
            if (num_matches(s + i, e - i, n, neg)) {
                if (neg) W(f, "-");
                out_raw(f, s + i, e - i);
                return;
            }
        }
    }
    if (n->kind == N_INT) {
        char buf[32];
        snprintf(buf, sizeof buf, "%lld", (long long)n->lit.u.i);
        W(f, buf);
    } else {
        SB b;
        sb_init(&b);
        fmt_float(n->lit.u.f, &b);
        if (!strchr(b.buf, '.') && !strchr(b.buf, 'e') && !strchr(b.buf, 'n') && !strchr(b.buf, 'i')) sb_puts(&b, ".0");
        out_raw(f, b.buf, b.len);
        sb_free(&b);
    }
}

/* ═══════════════════════════ precedence ═══════════════════════════════ */
enum { PR_LOW = 0, PR_PIPE = 1, PR_COAL = 2, PR_OR = 3, PR_AND = 4, PR_EQ = 5, PR_CMP = 6, PR_RANGE = 7,
       PR_BOR = 8, PR_BXOR = 9, PR_BAND = 10, PR_SHIFT = 11, PR_ADD = 12, PR_MUL = 13, PR_POW = 14,
       PR_CAST = 15, PR_UNARY = 16, PR_POST = 17, PR_PRIM = 18, PR_FORCE = 99 };

static int is_iscast(Node *n) { return n->kind == N_CAST && (n->flags & NF_NOT); }
static int is_recv(Node *n) {
    return n->kind == N_CALL && n->a && n->a->kind == N_IDENT && n->a->line == n->line && n->a->col == n->col &&
           !strcmp(n->a->name->name, "recv") && n->l1.n == 1 && n->l2.n == 0;
}
static int is_chanctor(Node *n) {
    return n->kind == N_CALL && n->a && n->a->kind == N_IDENT && n->a->line == n->line && n->a->col == n->col &&
           !strcmp(n->a->name->name, "chan");
}
static int bin_prec(int op) {
    switch (op) {
    case TK_PIPEPIPE: return PR_OR;
    case TK_AMPAMP: return PR_AND;
    case TK_EQEQ: case TK_BANGEQ: return PR_EQ;
    case TK_LT: case TK_GT: case TK_LTEQ: case TK_GTEQ: return PR_CMP;
    case TK_PIPE: return PR_BOR;
    case TK_CARET: return PR_BXOR;
    case TK_AMP: return PR_BAND;
    case TK_LSHIFT: case TK_RSHIFT: return PR_SHIFT;
    case TK_PLUS: case TK_MINUS: return PR_ADD;
    case TK_STAR: case TK_SLASH: case TK_PERCENT: return PR_MUL;
    case TK_STARSTAR: return PR_POW;
    case TK_CHANOP: return PR_LOW;
    default: return PR_LOW;
    }
}
static int prec(Node *n) {
    switch (n->kind) {
    case N_TERNARY: case N_COMPTIME: return PR_LOW;
    case N_CLOSURE: return (n->a && n->a->kind == N_BLOCK) ? PR_PRIM : PR_LOW;
    case N_BINOP: return bin_prec(n->op);
    case N_PIPE: return PR_PIPE;
    case N_COALESCE: return PR_COAL;
    case N_IN: return PR_CMP;
    case N_CAST: return is_iscast(n) ? PR_CMP : PR_CAST;
    case N_RANGE: return PR_RANGE;
    case N_UNARY: case N_AWAIT: case N_REF: case N_DEREF: case N_SPAWN: return PR_UNARY;
    case N_INT: return n->lit.u.i < 0 ? PR_UNARY : PR_PRIM;
    case N_FLOAT: return signbit(n->lit.u.f) ? PR_UNARY : PR_PRIM;
    case N_CALL: return is_recv(n) ? PR_UNARY : PR_POST;
    case N_MEMBER: case N_INDEX: case N_SLICE: case N_OPTMEMBER: case N_OPTINDEX: case N_PROPAGATE: return PR_POST;
    default: return PR_PRIM;
    }
}
static int src_paren(Node *n) { return (n->flags & NF_PAREN) != 0; }
static int needs_paren(Node *n, int minprec) { return src_paren(n) || prec(n) < minprec; }

/* follow-token codes for keywords */
enum { FOL_IN = 2000, FOL_NOTIN, FOL_IS, FOL_AS, FOL_LBRACE, FOL_ANDKW, FOL_ORKW };

/* rightmost exposed sub-expression (stops at parenthesised nodes) */
static Node *rightmost(Node *n) {
    for (;;) {
        Node *c = NULL;
        int mp = 0;
        switch (n->kind) {
        case N_BINOP:
            if (n->op == TK_CHANOP) { c = n->b; mp = 0; }
            else { c = n->b; mp = n->op == TK_STARSTAR ? PR_POW : bin_prec(n->op) + 1; }
            break;
        case N_PIPE: c = n->b; mp = PR_COAL; break;
        case N_COALESCE: c = n->b; mp = PR_OR; break;
        case N_IN: c = n->b; mp = PR_RANGE; break;
        case N_TERNARY: c = n->c; mp = PR_PIPE; break;
        case N_RANGE: if (!n->b) return n; c = n->b; mp = PR_BOR; break;
        case N_UNARY: if (n->op == TK_DOTDOT) { c = n->a; mp = 0; } else { c = n->a; mp = PR_UNARY; } break;
        case N_AWAIT: case N_REF: case N_DEREF: c = n->a; mp = PR_UNARY; break;
        case N_SPAWN: c = n->a; mp = PR_POST; break;
        case N_CALL: if (is_recv(n)) { c = n->l1.items[0]; mp = PR_UNARY; break; } return n;
        case N_CLOSURE: if (n->a && n->a->kind != N_BLOCK) { c = n->a; mp = 0; break; } return n;
        case N_COMPTIME: if (n->a && n->a->kind != N_BLOCK) { c = n->a; mp = 0; break; } return n;
        default: return n;
        }
        if (!c) return n;
        if (needs_paren(c, mp)) return NULL;
        n = c;
    }
}
static int q_safe(int fol) {
    switch (fol) {
    case TK_SEMI: case TK_RPAREN: case TK_RBRACKET: case TK_RBRACE: case TK_COMMA: case TK_DOT: case TK_QDOT:
    case TK_PLUS: case TK_STAR: case TK_SLASH: case TK_PERCENT: case TK_EQEQ: case TK_BANGEQ: case TK_LT:
    case TK_GT: case TK_LTEQ: case TK_GTEQ: case TK_AMPAMP: case TK_PIPEGT: case TK_QQ: case TK_QUESTION:
    case TK_COLON: case TK_FATARROW: case TK_EQ: case TK_DOTDOT: case TK_DOTDOTEQ: case TK_STARSTAR:
    case FOL_AS: case FOL_ANDKW: case FOL_ORKW:
        return 1;
    default: return 0;
    }
}
/* does the left operand need parentheses because of what follows it? */
static int lhs_unsafe(Node *l, int fol) {
    Node *r = rightmost(l);
    if (!r) return 0;
    if (r->kind == N_PROPAGATE && (!q_safe(fol) || fol == TK_DOT || fol == TK_DOTDOT || fol == TK_DOTDOTEQ || fol == TK_QDOT)) return 1;
    if (r->kind == N_RANGE && !r->b &&
        (fol == TK_PIPEPIPE || fol == TK_MINUS || fol == TK_STAR || fol == TK_AMP || fol == TK_PIPE ||
         fol == TK_CHANOP || fol == FOL_NOTIN || fol == TK_LPAREN || fol == TK_LBRACKET))
        return 1;
    if (r->kind == N_CAST && fol == TK_LT) return 1;
    return 0;
}
/* leftmost exposed sub-expression */
static Node *leftmost(Node *n) {
    for (;;) {
        Node *c = NULL;
        if (src_paren(n)) return n;
        switch (n->kind) {
        case N_BINOP: case N_PIPE: case N_COALESCE: case N_IN: case N_CAST: case N_TERNARY:
        case N_MEMBER: case N_INDEX: case N_SLICE: case N_OPTMEMBER: case N_OPTINDEX: case N_PROPAGATE:
            c = n->a; break;
        case N_RANGE: c = n->a; break;
        case N_CALL: if (is_recv(n) || is_chanctor(n)) return n; c = n->a; break;
        default: return n;
        }
        if (!c) return n;
        n = c;
    }
}
static int starts_with_brace(Node *n) {
    Node *l = leftmost(n);
    return !src_paren(l) && (l->kind == N_MAP || l->kind == N_BLOCK);
}

/* ═══════════════════════════ forward decls ════════════════════════════ */
static void pexpr(F *f, Node *n, int minprec);
static void pexpr_fol(F *f, Node *n, int minprec, int fol);
static void pparen(F *f, Node *n);
static void pstmt(F *f, Node *s, int last, Node *next, int semi_src);
static void pblock(F *f, Node *b);
static void pblock_expr(F *f, Node *b);
static void ppat(F *f, Node *p);
static void ptype(F *f, TypeAnn *t);
static void pbody(F *f, NodeList *l, Node *blk, int close_line, size_t close_off);
static size_t node_start(F *f, Node *n);

/* ═══════════════════════════ types ════════════════════════════════════ */
static int wordy(int k) { return k == FT_ID || k == FT_NUM || k == FT_STR || k == FT_AT; }
static int need_space(int a, int b) {
    if (a == TK_COMMA || a == TK_COLON) return 1;
    if (a == TK_ARROW || b == TK_ARROW || a == TK_PLUS || b == TK_PLUS || a == TK_EQ || b == TK_EQ ||
        a == TK_FATARROW || b == TK_FATARROW) return 1;
    if (wordy(a) && wordy(b)) return 1;
    if ((a == TK_GT || a == TK_RSHIFT || a == TK_RPAREN) && wordy(b)) return 1;
    return 0;
}
static void join(F *f, int i, int j) {
    int k;
    for (k = i; k < j; k++) {
        if (k > i && need_space(f->tk[k - 1].kind, f->tk[k].kind)) W(f, " ");
        out_raw(f, f->src + f->tk[k].s, f->tk[k].e - f->tk[k].s);
    }
}
static int ty_skip(F *f, int i, int *pend);
static int ty_close(F *f, int i, int *pend) {
    if (*pend) { (*pend)--; return i; }
    if (tkind(f, i) == TK_GT) return i + 1;
    if (tkind(f, i) == TK_RSHIFT) { (*pend)++; return i + 1; }
    return -1;
}
static int ty_at_gt(F *f, int i, int pend) { return pend || tkind(f, i) == TK_GT || tkind(f, i) == TK_RSHIFT; }
static int ty_list(F *f, int i, int *pend, int close) {
    while (i >= 0 && i < f->nt && tkind(f, i) != close) {
        i = ty_skip(f, i, pend);
        if (i < 0) return -1;
        if (*pend || tkind(f, i) != TK_COMMA) break;
        i++;
    }
    return tkind(f, i) == close ? i + 1 : -1;
}
static int ty_skip(F *f, int i, int *pend) {
    int k = tkind(f, i);
    if (k == TK_QUESTION || k == TK_STAR || k == TK_AMP) { i++; k = tkind(f, i); }
    if (k == TK_LBRACKET) {
        i++;
        if (tkind(f, i) == FT_NUM) i++;
        if (tkind(f, i) != TK_RBRACKET) return -1;
        i++;
        k = tkind(f, i);
    }
    if (tis(f, i, "fn")) {
        i++;
        if (tkind(f, i) != TK_LPAREN) return -1;
        i = ty_list(f, i + 1, pend, TK_RPAREN);
        if (i < 0) return -1;
        if (tkind(f, i) == TK_ARROW) i = ty_skip(f, i + 1, pend);
        return i;
    }
    if (k == TK_LPAREN) return ty_list(f, i + 1, pend, TK_RPAREN);
    if (tis(f, i, "chan")) {
        i++;
        if (tkind(f, i) == TK_LT) {
            i = ty_skip(f, i + 1, pend);
            if (i < 0) return -1;
            i = ty_close(f, i, pend);
        }
        return i;
    }
    if (k != FT_ID) return -1;
    i++;
    while (tkind(f, i) == TK_DOT && tkind(f, i + 1) == FT_ID) i += 2;
    if (tkind(f, i) == TK_LT) {
        i++;
        while (i >= 0 && i < f->nt && !ty_at_gt(f, i, *pend)) {
            i = ty_skip(f, i, pend);
            if (i < 0) return -1;
            if (*pend || tkind(f, i) != TK_COMMA) break;
            i++;
        }
        if (i < 0) return -1;
        i = ty_close(f, i, pend);
    }
    return i;
}
static int ty_valid(F *f, TypeAnn *t, int i, int j) {
    const char *nm = t->name ? t->name->name : "";
    int k;
    if (!strcmp(nm, "tuple")) { for (k = i; k < j; k++) if (tkind(f, k) == TK_LPAREN) return 1; return 0; }
    if (!strcmp(nm, "Self")) { for (k = i; k < j; k++) if (tis(f, k, "self") || tis(f, k, "Self")) return 1; return 0; }
    for (k = i; k < j; k++) if (tis(f, k, nm)) return 1;
    return 0;
}
static void ptype_ast(F *f, TypeAnn *t) {
    int i;
    if (t->nullable) W(f, "?");
    else if (t->pointer) W(f, "*");
    else if (t->ref) W(f, "&");
    if (t->array) {
        if (t->array_size) { char b[32]; snprintf(b, sizeof b, "[%lld]", (long long)t->array_size); W(f, b); }
        else W(f, "[]");
    }
    if (!t->name) { W(f, "any"); return; }
    if (!strcmp(t->name->name, "fn")) {
        W(f, "fn(");
        for (i = 0; i < t->nparams; i++) { if (i) W(f, ", "); ptype_ast(f, t->params[i]); }
        W(f, ")");
        return;
    }
    if (!strcmp(t->name->name, "tuple")) {
        W(f, "(");
        for (i = 0; i < t->nparams; i++) { if (i) W(f, ", "); ptype_ast(f, t->params[i]); }
        W(f, ")");
        return;
    }
    WS(f, t->name);
    if (t->nparams) {
        W(f, "<");
        for (i = 0; i < t->nparams; i++) { if (i) W(f, ", "); ptype_ast(f, t->params[i]); }
        W(f, ">");
    }
}
static void ptype(F *f, TypeAnn *t) {
    if (!f->fstr && f->nt) {
        int i = tok_at(f, off_of(f, t->line, t->col));
        if (i >= 0) {
            int pend = 0, j = ty_skip(f, i, &pend);
            if (j > i && pend == 0 && ty_valid(f, t, i, j)) { join(f, i, j); return; }
        }
    }
    ptype_ast(f, t);
}

/* ═══════════════════════════ lists ════════════════════════════════════ */
enum { E_EXPR, E_ARG, E_SPREAD, E_KW, E_KV, E_FLD, E_BASE, E_PARAM, E_CPARAM };
typedef struct Ent { int kind; Node *a, *b; Sym *k; size_t koff; } Ent;

static void pparam(F *f, Node *p, int closure);

static void pent(F *f, Ent *e) {
    switch (e->kind) {
    case E_EXPR: pexpr_fol(f, e->a, 0, TK_COMMA); break;
    case E_ARG:
        if (e->a->kind == N_RANGE && !e->a->a && !src_paren(e->a)) { pparen(f, e->a); }
        else pexpr_fol(f, e->a, 0, TK_COMMA);
        break;
    case E_SPREAD: W(f, ".."); pexpr_fol(f, e->a, 0, TK_COMMA); break;
    case E_KW: WS(f, e->k); W(f, ": "); pexpr_fol(f, e->a, 0, TK_COMMA); break;
    case E_KV: pexpr_fol(f, e->a, 0, TK_COLON); W(f, ": "); pexpr_fol(f, e->b, 0, TK_COMMA); break;
    case E_FLD:
        WS(f, e->k);
        if (!(e->a->kind == N_IDENT && e->a->name == e->k && !src_paren(e->a) && noff(f, e->a) == e->koff && e->koff != (size_t)-1)) {
            W(f, ": ");
            pexpr_fol(f, e->a, 0, TK_COMMA);
        }
        break;
    case E_BASE: W(f, ".."); pexpr_fol(f, e->a, 0, TK_COMMA); break;
    case E_PARAM: pparam(f, e->a, 0); break;
    case E_CPARAM: pparam(f, e->a, 1); break;
    }
}
static size_t ent_start(F *f, Ent *e) {
    size_t s = node_start(f, e->a);
    if (e->koff != (size_t)-1 && e->koff < s) s = e->koff;
    return s;
}
static int list_has_comments(F *f, int o, int c) {
    int i, d;
    if (o < 0 || c <= o) return 0;
    d = f->dp[o] + 1;
    for (i = f->ci; i < f->ncm; i++) {
        Cm *m = &f->cm[i];
        if (m->off <= f->tk[o].s) continue;
        if (m->off >= f->tk[c].s) break;
        if (!m->used && m->depth == d) return 1;
    }
    return 0;
}
static void line_widths(SB *b, int startcol, int *first, int *last, int *nlines) {
    size_t i;
    int w = startcol, lines = 1;
    *first = -1;
    for (i = 0; i < b->len; i++) {
        if (b->buf[i] == '\n') { if (*first < 0) *first = w; w = 0; lines++; continue; }
        if (((unsigned char)b->buf[i] & 0xC0) != 0x80) w++;
    }
    if (*first < 0) *first = w;
    *last = w;
    *nlines = lines;
}

enum { L_PAD = 1, L_NOBREAK = 2, L_SINGLEOK = 4, L_TUPLE1 = 8 };
static void plist_flat(F *f, const char *open, const char *close, Ent *e, int n, int flags) {
    int i;
    W(f, open);
    if ((flags & L_PAD) && n) W(f, " ");
    for (i = 0; i < n; i++) { if (i) W(f, ", "); pent(f, &e[i]); }
    if ((flags & L_TUPLE1) && n == 1) W(f, ",");
    if ((flags & L_PAD) && n) W(f, " ");
    W(f, close);
}
static void plist(F *f, const char *open, const char *close, Ent *e, int n, int otok, int flags) {
    int multi = 0, i, ctok = otok >= 0 ? f->mt[otok] : -1;
    if (n == 0) { W(f, open); W(f, close); return; }
    if (!f->trial && !f->inl && !(flags & L_NOBREAK)) {
        if (otok >= 0 && ctok > otok && list_has_comments(f, otok, ctok)) multi = 1;
        else if (n >= 2 || (flags & L_SINGLEOK)) {
            SB tmp, *save = f->o;
            int sc = f->col, sbl = f->bol, sbs = f->blockstart, sic = f->in_cont, first, last, lines;
            int start = cur_col(f);
            sb_init(&tmp);
            f->o = &tmp; f->trial++; f->col = start; f->bol = 0;
            plist_flat(f, open, close, e, n, flags);
            f->trial--; f->o = save; f->col = sc; f->bol = sbl; f->blockstart = sbs; f->in_cont = sic;
            line_widths(&tmp, start, &first, &last, &lines);
            if (first > FMT_WIDTH || last > FMT_WIDTH) multi = 1;
            sb_free(&tmp);
        }
    }
    if (!multi) { plist_flat(f, open, close, e, n, flags); return; }
    {
        int sic = f->in_cont;
        W(f, open);
        nl(f);
        f->ind++;
        f->in_cont = 0;
        for (i = 0; i < n; i++) {
            f->blockstart = 1;
            release(f, ent_start(f, &e[i]));
            pent(f, &e[i]);
            W(f, ",");
            nl(f);
        }
        f->blockstart = 1;
        if (ctok >= 0) release(f, f->tk[ctok].s);
        f->blockstart = 0;
        f->ind--;
        f->in_cont = sic;
        W(f, close);
    }
}

static Ent *ents_new(int n) { return (Ent *)calloc((size_t)(n ? n : 1), sizeof(Ent)); }

/* ═══════════════════════════ start offsets ════════════════════════════ */
static void min_off(F *f, Node *n, size_t *best) {
    int i;
    size_t o;
    if (!n) return;
    o = noff(f, n);
    if (o < *best) *best = o;
    if (n->kind == N_FSTR || n->kind == N_SHELL || n->kind == N_SQL || n->kind == N_BLOCK) return;
    min_off(f, n->a, best); min_off(f, n->b, best); min_off(f, n->c, best); min_off(f, n->d, best);
    for (i = 0; i < n->l1.n; i++) min_off(f, n->l1.items[i], best);
    for (i = 0; i < n->l2.n; i++) min_off(f, n->l2.items[i], best);
    for (i = 0; i < n->l3.n; i++) min_off(f, n->l3.items[i], best);
}

static int is_mod_word(F *f, int k, int structfield) {
    static const char *mods[] = { "pub", "priv", "static", "async", "abstract", "override", NULL };
    int i;
    if (tkind(f, k) != FT_ID) return 0;
    if (k > 0 && tkind(f, k - 1) == TK_DOT) return 0;
    for (i = 0; mods[i]; i++) if (tis(f, k, mods[i])) return 1;
    if (structfield && (tis(f, k, "var") || tis(f, k, "let"))) return 1;
    return 0;
}
static int is_decl_kind(int k) {
    return k == N_LET || k == N_CONST || k == N_FN || k == N_CLASS || k == N_STRUCT || k == N_IMPL ||
           k == N_INTERFACE || k == N_ENUM || k == N_ACTOR || k == N_IMPORT || k == N_MODULE || k == N_MACRO ||
           k == N_FIELD;
}
static int is_loop(int k) { return k == N_WHILE || k == N_FORIN || k == N_FORC || k == N_DOWHILE; }

/* first token of the decorator/modifier/label prefix of a statement, or the node token */
static int prefix_tok(F *f, Node *n, int structfield) {
    int k = ntok(f, n);
    if (k < 0) return -1;
    if (is_loop(n->kind)) {
        if (n->ndecos && k >= 2 && tkind(f, k - 1) == TK_COLON && tkind(f, k - 2) == FT_ID) return k - 2;
        if (n->ndecos && k >= 3 && tkind(f, k - 1) == TK_SEMI && tkind(f, k - 2) == TK_COLON && tkind(f, k - 3) == FT_ID) return k - 3;
        return k;
    }
    if (!is_decl_kind(n->kind)) return k;
    for (;;) {
        int moved = 0;
        while (k > 0 && is_mod_word(f, k - 1, structfield)) { k--; moved = 1; }
        for (;;) {
            int j = k - 1;
            while (j >= 0 && tkind(f, j) == TK_SEMI) j--;
            if (j >= 0 && tkind(f, j) == FT_AT) { k = j; moved = 1; continue; }
            if (j >= 0 && tkind(f, j) == TK_RPAREN && f->mt[j] > 0 && tkind(f, f->mt[j] - 1) == FT_AT) { k = f->mt[j] - 1; moved = 1; continue; }
            break;
        }
        if (!moved) break;
    }
    return k;
}

static size_t node_start(F *f, Node *n) {
    size_t best = (size_t)-1;
    min_off(f, n, &best);
    if (!f->fstr && n && (is_decl_kind(n->kind) || is_loop(n->kind))) {
        int k = prefix_tok(f, n, 0);
        if (k >= 0 && f->tk[k].s < best) best = f->tk[k].s;
    }
    return best;
}

/* ═══════════════════════════ expressions ══════════════════════════════ */
static void cont_begin(F *f, int *began) {
    if (!f->in_cont) { f->ind++; f->in_cont = 1; *began = 1; }
}
static void cont_end(F *f, int began) {
    if (began) { f->ind--; f->in_cont = 0; }
}
static int brk_before(F *f, int k) { return k > 0 && !f->inl && f->tk[k].line > f->tk[k - 1].line; }
static int brk_after(F *f, int k) { return k >= 0 && k + 1 < f->nt && !f->inl && f->tk[k + 1].line > f->tk[k].line; }

static void pargs(F *f, Node *call, int otok) {
    int n = call->l1.n + call->l2.n, i, j = 0;
    Ent *e = ents_new(n);
    for (i = 0; i < call->l1.n; i++, j++) {
        Node *a = call->l1.items[i];
        e[j].koff = (size_t)-1;
        if (a->kind == N_UNARY && a->op == TK_DOTDOT) { e[j].kind = E_SPREAD; e[j].a = a->a; }
        else { e[j].kind = E_ARG; e[j].a = a; }
    }
    for (i = 0; i < call->l2.n; i++, j++) {
        e[j].kind = E_KW; e[j].a = call->l2.items[i]; e[j].k = call->syms[i]; e[j].koff = (size_t)-1;
    }
    plist(f, "(", ")", e, n, otok, 0);
    free(e);
}

static void pfpart(F *f, Node *p, int is_fstr);
static void ptemplate(F *f, Node *n) {
    int i;
    W(f, n->kind == N_SHELL ? "$`" : "@sql`");
    for (i = 0; i < n->l1.n; i++) {
        Node *p = n->l1.items[i];
        if (p->kind == N_STR) {
            Str *s = AS_STR(p->lit);
            int64_t k;
            SB b;
            sb_init(&b);
            for (k = 0; k < s->len; k++) {
                char c = s->data[k];
                if (c == '`' || c == '{' || c == '}') sb_putc(&b, '\\');
                sb_putc(&b, c);
            }
            out_raw(f, b.buf ? b.buf : "", b.len);
            sb_free(&b);
        } else pfpart(f, p, 0);
    }
    W(f, "`");
}

static size_t spec_colon(const char *s, size_t len) {
    size_t i;
    int depth = 0, q = 0;
    for (i = 0; i < len; i++) {
        char c = s[i];
        if (c == '"') {
            i++;
            while (i < len && s[i] != '"') { if (s[i] == '\\') i++; i++; }
            continue;
        }
        if (c == '(' || c == '[' || c == '{') depth++;
        else if (c == ')' || c == ']' || c == '}') depth--;
        else if (depth == 0 && c == '?') {
            if (i + 1 < len && (s[i + 1] == '.' || s[i + 1] == '?')) { i++; continue; }
            q++;
        } else if (depth == 0 && c == ':') {
            if (i + 1 < len && s[i + 1] == ':') { i++; continue; }
            if (q > 0) { q--; continue; }
            return i;
        }
    }
    return (size_t)-1;
}

static void pfpart(F *f, Node *p, int is_fstr) {
    W(f, "{");
    if (p->flags & NF_PUB) {
        Str *s = AS_STR(p->lit);
        out_raw(f, s->data, (size_t)s->len);
        if (p->op == 's') W(f, "!s");
    } else {
        SB tmp, *save = f->o;
        int sinl = f->inl, sfs = f->fstr, scol = f->col, sbol = f->bol, wrap = 0;
        size_t L;
        sb_init(&tmp);
        f->o = &tmp; f->inl = 1; f->fstr = 1; f->bol = 0; f->col = 0;
        pexpr(f, p->a, 0);
        f->o = save; f->inl = sinl; f->fstr = sfs; f->col = scol; f->bol = sbol;
        L = tmp.len;
        if (L == 0) wrap = 1;
        else {
            if (is_fstr && spec_colon(tmp.buf, L) != (size_t)-1) wrap = 1;
            if (tmp.buf[L - 1] == '=') wrap = 1;
            if (L >= 2 && tmp.buf[L - 2] == '!' && (tmp.buf[L - 1] == 'r' || tmp.buf[L - 1] == 's')) wrap = 1;
        }
        if (wrap) W(f, "(");
        else if (is_fstr && tmp.buf[0] == '{') W(f, " ");
        out_raw(f, tmp.buf ? tmp.buf : "", tmp.len);
        if (wrap) W(f, ")");
        else if (is_fstr && tmp.buf[0] == '{') W(f, " ");
        sb_free(&tmp);
        if (p->op == 'r') W(f, "!r");
        else if (p->op == 's') W(f, "!s");
    }
    if (p->str) { W(f, ":"); out_raw(f, p->str, p->slen); }
    W(f, "}");
}

static void pfstr(F *f, Node *n) {
    int i;
    W(f, "f\"");
    for (i = 0; i < n->l1.n; i++) {
        Node *p = n->l1.items[i];
        if (p->kind == N_STR) esc_put(f, AS_STR(p->lit)->data, (size_t)AS_STR(p->lit)->len, 1);
        else pfpart(f, p, 1);
    }
    W(f, "\"");
}

static void pclosure(F *f, Node *n) {
    int k = ntok(f, n);
    int fnform = (k >= 0 && tis(f, k, "fn")) || (k < 0 && word_at(f, noff(f, n), "fn"));
    Ent *e = ents_new(n->l1.n);
    int i;
    for (i = 0; i < n->l1.n; i++) { e[i].kind = fnform ? E_PARAM : E_CPARAM; e[i].a = n->l1.items[i]; e[i].koff = (size_t)-1; }
    if (fnform) {
        W(f, "fn");
        plist(f, "(", ")", e, n->l1.n, k >= 0 ? k + 1 : -1, 0);
    } else if (n->l1.n == 0) W(f, "||");
    else plist_flat(f, "|", "|", e, n->l1.n, 0);
    free(e);
    if (n->type) { W(f, " -> "); ptype(f, n->type); }
    W(f, " ");
    if (n->a->kind == N_BLOCK) pblock_expr(f, n->a);
    else if (starts_with_brace(n->a)) { pparen(f, n->a); }
    else pexpr(f, n->a, 0);
}

static void pchain(F *f, Node *n);
static int is_spine(Node *b);
static void pmatch(F *f, Node *n);
static void pif(F *f, Node *n, int expr);
static void preceive(F *f, Node *n);

/* postfix chain: base + member/call/index ops, with preserved line breaks before '.' */
static void pchain(F *f, Node *n) {
    Node *spine[256];
    int ns = 0, i, began = 0;
    Node *base = n;
    while (ns < 256) {
        if (is_spine(base) && (ns == 0 || !src_paren(base))) {
            spine[ns++] = base;
            base = base->a;
        } else break;
    }
    if (ns == 0) return;
    {
        Node *first = spine[ns - 1];
        int fol = first->kind == N_CALL ? TK_LPAREN : (first->kind == N_INDEX || first->kind == N_SLICE) ? TK_LBRACKET :
                  first->kind == N_OPTMEMBER || first->kind == N_OPTINDEX ? TK_QDOT : first->kind == N_PROPAGATE ? TK_QUESTION : TK_DOT;
        if (needs_paren(base, PR_POST) || lhs_unsafe(base, fol)) { pparen(f, base); }
        else pexpr(f, base, PR_POST);
    }
    for (i = ns - 1; i >= 0; i--) {
        Node *op = spine[i];
        switch (op->kind) {
        case N_MEMBER: case N_OPTMEMBER: {
            int k = ntok(f, op);
            if (k >= 0 && brk_before(f, k)) {
                cont_begin(f, &began);
                release(f, f->tk[k].s);
                nl(f);
            }
            W(f, op->kind == N_MEMBER ? "." : "?.");
            WS(f, op->name);
            break;
        }
        case N_CALL: {
            int k = ntok(f, op);
            pargs(f, op, (k >= 0 && tkind(f, k) == TK_LPAREN) ? k : -1);
            break;
        }
        case N_INDEX:
            W(f, "["); pexpr(f, op->b, 0); W(f, "]");
            break;
        case N_OPTINDEX:
            W(f, "?.["); pexpr(f, op->b, 0); W(f, "]");
            break;
        case N_SLICE:
            W(f, "[");
            if (op->b) pexpr_fol(f, op->b, 0, TK_COLON);
            W(f, ":");
            if (op->c) pexpr_fol(f, op->c, 0, TK_COLON);
            if (op->d) { W(f, ":"); pexpr(f, op->d, 0); }
            W(f, "]");
            break;
        case N_PROPAGATE:
            W(f, "?");
            break;
        }
    }
    cont_end(f, began);
}

static int is_spine(Node *b) {
    int k = b->kind;
    return k == N_MEMBER || k == N_OPTMEMBER || k == N_INDEX || k == N_SLICE || k == N_OPTINDEX || k == N_PROPAGATE ||
           (k == N_CALL && !is_recv(b) && !is_chanctor(b));
}
/* a postfix op directly after `x?` would lex differently (x?.y, x??, x?(..)): find the outermost such op */
static Node *spine_split_at(Node *n) {
    Node *b = n;
    while (b && is_spine(b) && (b == n || !src_paren(b))) {
        if (b->a && b->a->kind == N_PROPAGATE && !src_paren(b->a)) return b;
        b = b->a;
    }
    return NULL;
}
static void pchain_split(F *f, Node *n) {
    Node *b = spine_split_at(n);
    if (!b) { pchain(f, n); return; }
    b->a->flags |= NF_PAREN;
    pchain(f, n);
    b->a->flags &= ~NF_PAREN;
}

static void pbinop_like(F *f, Node *n, const char *op, Node *l, int lp, int lfol, Node *r, int rp) {
    int k = ntok(f, n), began = 0;
    if (needs_paren(l, lp) || lhs_unsafe(l, lfol)) { pparen(f, l); }
    else pexpr(f, l, lp);
    if (k >= 0 && brk_after(f, k)) {
        W(f, " "); W(f, op);
        cont_begin(f, &began);
        release(f, node_start(f, r));
        nl(f);
    } else if (k >= 0 && brk_before(f, k)) {
        cont_begin(f, &began);
        release(f, f->tk[k].s);
        nl(f);
        W(f, op); W(f, " ");
    } else { W(f, " "); W(f, op); W(f, " "); }
    pexpr(f, r, rp);
    cont_end(f, began);
}

static void pexpr_inner(F *f, Node *n) {
    int i;
    switch (n->kind) {
    case N_INT: case N_FLOAT: pnumber(f, n); return;
    case N_BOOL: W(f, n->lit.u.i ? "true" : "false"); return;
    case N_NONE: W(f, "none"); return;
    case N_STR: pstring(f, n); return;
    case N_FSTR: pfstr(f, n); return;
    case N_SHELL: case N_SQL: ptemplate(f, n); return;
    case N_IDENT: WS(f, n->name); return;
    case N_ARRAY: {
        Ent *e = ents_new(n->l1.n);
        for (i = 0; i < n->l1.n; i++) { e[i].kind = E_EXPR; e[i].a = n->l1.items[i]; e[i].koff = (size_t)-1; }
        plist(f, "[", "]", e, n->l1.n, ntok(f, n), 0);
        free(e);
        return;
    }
    case N_MAP: {
        Ent *e = ents_new(n->l1.n);
        for (i = 0; i < n->l1.n; i++) { e[i].kind = E_KV; e[i].a = n->l1.items[i]; e[i].b = n->l2.items[i]; e[i].koff = (size_t)-1; }
        plist(f, "{", "}", e, n->l1.n, ntok(f, n), L_SINGLEOK);
        free(e);
        return;
    }
    case N_TUPLE: {
        Ent *e = ents_new(n->l1.n);
        int k = ntok(f, n);
        for (i = 0; i < n->l1.n; i++) { e[i].kind = E_EXPR; e[i].a = n->l1.items[i]; e[i].koff = (size_t)-1; }
        if (n->l1.n == 1) plist_flat(f, "(", ")", e, 1, L_TUPLE1);
        else plist(f, "(", ")", e, n->l1.n, (k >= 0 && tkind(f, k) == TK_LPAREN) ? k : -1, 0);
        free(e);
        return;
    }
    case N_MEMBER: case N_OPTMEMBER: case N_INDEX: case N_SLICE: case N_OPTINDEX: case N_PROPAGATE:
        pchain_split(f, n);
        return;
    case N_CALL:
        if (is_recv(n)) {
            Node *a = n->l1.items[0];
            W(f, "<-");
            pexpr(f, a, PR_UNARY);
            return;
        }
        if (is_chanctor(n)) {
            int k = ntok(f, n);
            W(f, "chan");
            if (k >= 0 && tkind(f, k + 1) == TK_LT) {
                int pend = 0, j = ty_skip(f, k + 2, &pend);
                if (j > 0) j = ty_close(f, j, &pend);
                if (j > 0 && pend == 0 && tkind(f, j) == TK_LPAREN) { join(f, k + 1, j); pargs(f, n, j); return; }
            }
            pargs(f, n, -1);
            return;
        }
        pchain_split(f, n);
        return;
    case N_CLOSURE: pclosure(f, n); return;
    case N_TERNARY:
        if (needs_paren(n->a, PR_PIPE) || lhs_unsafe(n->a, TK_QUESTION)) { pparen(f, n->a); }
        else pexpr(f, n->a, PR_PIPE);
        W(f, " ? ");
        pexpr_fol(f, n->b, PR_PIPE, TK_COLON);
        W(f, " : ");
        pexpr(f, n->c, PR_PIPE);
        return;
    case N_CAST:
        if (needs_paren(n->a, is_iscast(n) ? PR_CMP : PR_CAST) || lhs_unsafe(n->a, is_iscast(n) ? FOL_IS : FOL_AS)) {
            pparen(f, n->a);
        } else pexpr(f, n->a, is_iscast(n) ? PR_CMP : PR_CAST);
        if (is_iscast(n)) W(f, (n->flags & NF_SELFMUT) ? " is not " : " is ");
        else W(f, " as ");
        ptype(f, n->type);
        return;
    case N_PIPE: {
        /* flatten left-assoc pipe chain */
        Node *chain[256];
        int nc = 0, began = 0;
        Node *b = n;
        while (b->kind == N_PIPE && nc < 256 && (nc == 0 || !src_paren(b))) { chain[nc++] = b; b = b->a; }
        if (needs_paren(b, PR_PIPE) || lhs_unsafe(b, TK_PIPEGT)) { pparen(f, b); }
        else pexpr(f, b, PR_PIPE);
        for (i = nc - 1; i >= 0; i--) {
            Node *p = chain[i];
            int k = ntok(f, p);
            if (k >= 0 && brk_before(f, k)) {
                cont_begin(f, &began); release(f, f->tk[k].s); nl(f); W(f, "|> ");
            } else if (k >= 0 && brk_after(f, k)) {
                W(f, " |>"); cont_begin(f, &began); release(f, node_start(f, p->b)); nl(f);
            } else W(f, " |> ");
            if (i > 0 && lhs_unsafe(p->b, TK_PIPEGT)) { pparen(f, p->b); }
            else pexpr(f, p->b, PR_COAL);
        }
        cont_end(f, began);
        return;
    }
    case N_SOME: case N_OK: case N_ERR: {
        const char *kw = n->kind == N_SOME ? "some" : n->kind == N_OK ? "ok" : "err";
        W(f, kw);
        W(f, "(");
        if (!(n->a->kind == N_NONE && !src_paren(n->a) && tkind(f, ntok(f, n->a)) == TK_RPAREN)) pexpr(f, n->a, 0);
        W(f, ")");
        return;
    }
    case N_AWAIT: case N_REF: case N_DEREF: {
        Node *a = n->a;
        Node *lm;
        W(f, n->kind == N_AWAIT ? "await " : n->kind == N_REF ? "&" : "*");
        lm = needs_paren(a, PR_UNARY) ? NULL : leftmost(a);
        if (n->kind != N_AWAIT && lm && ((lm->kind == N_REF && n->kind == N_REF) || (lm->kind == N_DEREF && n->kind == N_DEREF) ||
                                         (lm->kind == N_UNARY && lm->op == TK_MINUS && n->kind == N_REF)))
            W(f, " ");
        pexpr(f, a, PR_UNARY);
        return;
    }
    case N_UNARY: {
        Node *a = n->a;
        if (n->op == TK_DOTDOT) { W(f, ".."); pexpr(f, a, 0); return; }
        if (n->op == TK_BANG && word_at(f, noff(f, n), "not")) W(f, "not ");
        else {
            W(f, tok_op_str(n->op));
            if (!needs_paren(a, PR_UNARY)) {
                Node *lm = leftmost(a);
                if (n->op == TK_MINUS && ((lm->kind == N_UNARY && lm->op == TK_MINUS) ||
                                          ((lm->kind == N_INT || lm->kind == N_FLOAT) && prec(lm) == PR_UNARY)))
                    W(f, " ");
            }
        }
        if (needs_paren(a, PR_UNARY) || ((a->kind == N_INT || a->kind == N_FLOAT) && n->op == TK_MINUS)) {
            pparen(f, a);
        } else pexpr(f, a, PR_UNARY);
        return;
    }
    case N_SIZEOF: W(f, "sizeof("); WS(f, n->name); W(f, ")"); return;
    case N_STRUCTLIT: {
        int nf = n->l1.n + (n->a ? 1 : 0), k = ntok(f, n), j = 0;
        Ent *e = ents_new(nf);
        for (i = 0; i < n->l1.n; i++, j++) {
            Node *v = n->l1.items[i];
            e[j].kind = E_FLD; e[j].a = v; e[j].k = n->syms[i]; e[j].koff = (size_t)-1;
            if (v->kind == N_IDENT && v->name == n->syms[i]) e[j].koff = noff(f, v);
            /* field name position: the field token is the shorthand value itself, otherwise unknown */
        }
        if (n->a) { e[j].kind = E_BASE; e[j].a = n->a; e[j].koff = (size_t)-1; j++; }
        /* shorthand only where the source used it (value node at the field-name token) */
        for (i = 0; i < n->l1.n; i++) {
            Node *v = n->l1.items[i];
            if (e[i].koff != (size_t)-1) {
                int vk = ntok(f, v);
                /* `x: x` has a ':' before the value; shorthand has ',' or '{' before */
                if (vk < 0 || tkind(f, vk - 1) == TK_COLON) e[i].koff = (size_t)-1 - 1;
            }
        }
        WS(f, n->name);
        W(f, " ");
        plist(f, "{", "}", e, nf, (k >= 0 && tkind(f, k + 1) == TK_LBRACE) ? k + 1 : -1, L_PAD | L_SINGLEOK);
        free(e);
        return;
    }
    case N_RANGE:
        if (n->a) {
            if (needs_paren(n->a, PR_BOR) || lhs_unsafe(n->a, TK_DOTDOT)) { pparen(f, n->a); }
            else pexpr(f, n->a, PR_BOR);
        }
        W(f, (n->flags & NF_INCLUSIVE) ? "..=" : "..");
        if (n->b) pexpr(f, n->b, PR_BOR);
        return;
    case N_COALESCE: pbinop_like(f, n, "??", n->a, PR_COAL, TK_QQ, n->b, PR_OR); return;
    case N_IN: {
        int notin = (n->flags & NF_NOT) != 0;
        pbinop_like(f, n, notin ? "not in" : "in", n->a, PR_CMP, notin ? FOL_NOTIN : FOL_IN, n->b, PR_RANGE);
        return;
    }
    case N_BINOP: {
        const char *op = tok_op_str(n->op);
        int p = bin_prec(n->op), fol = n->op;
        if (n->op == TK_CHANOP) {
            if (needs_paren(n->a, PR_POST) || lhs_unsafe(n->a, TK_CHANOP)) { pparen(f, n->a); }
            else pexpr(f, n->a, PR_POST);
            W(f, " <- ");
            pexpr(f, n->b, 0);
            return;
        }
        if (n->op == TK_AMPAMP && word_at(f, noff(f, n), "and")) { op = "and"; fol = FOL_ANDKW; }
        else if (n->op == TK_PIPEPIPE && word_at(f, noff(f, n), "or")) { op = "or"; fol = FOL_ORKW; }
        if (n->op == TK_STARSTAR) pbinop_like(f, n, op, n->a, PR_CAST, fol, n->b, PR_POW);
        else pbinop_like(f, n, op, n->a, p, fol, n->b, p + 1);
        return;
    }
    case N_COMPTIME:
        W(f, "comptime ");
        if (n->a->kind == N_BLOCK) pblock_expr(f, n->a);
        else pexpr(f, n->a, 0);
        return;
    case N_SPAWN:
        W(f, "spawn ");
        pexpr(f, n->a, PR_POST);
        return;
    case N_IF: pif(f, n, 1); return;
    case N_MATCH: pmatch(f, n); return;
    case N_BLOCK: pblock(f, n); return;
    case N_UNSAFE: W(f, "unsafe "); pblock(f, n->a); return;
    default:
        /* statements in expression position (should not happen) */
        pstmt(f, n, 1, NULL, 1);
        return;
    }
}

static void pparen(F *f, Node *n) {
    int sic = f->in_cont;
    W(f, "(");
    pexpr_inner(f, n);
    W(f, ")");
    f->in_cont = sic;
}
static void pexpr(F *f, Node *n, int minprec) {
    if (needs_paren(n, minprec)) {
        int sic = f->in_cont;
        W(f, "(");
        pexpr_inner(f, n);
        W(f, ")");
        f->in_cont = sic;
        return;
    }
    pexpr_inner(f, n);
}
/* expression followed by a token of kind `fol` */
static void pexpr_fol(F *f, Node *n, int minprec, int fol) {
    if (needs_paren(n, minprec) || lhs_unsafe(n, fol)) {
        int sic = f->in_cont;
        W(f, "(");
        pexpr_inner(f, n);
        W(f, ")");
        f->in_cont = sic;
        return;
    }
    pexpr_inner(f, n);
}
/* a struct literal not protected by brackets (would end an if/while/for/match head) */
static int exposes_struct(Node *n) {
    if (!n || src_paren(n)) return 0;
    switch (n->kind) {
    case N_STRUCTLIT: return 1;
    case N_BINOP: case N_PIPE: case N_COALESCE: case N_IN: case N_RANGE:
        return exposes_struct(n->a) || exposes_struct(n->b);
    case N_TERNARY: return exposes_struct(n->a) || exposes_struct(n->b) || exposes_struct(n->c);
    case N_CAST: case N_UNARY: case N_AWAIT: case N_REF: case N_DEREF: case N_SPAWN: case N_PROPAGATE:
    case N_MEMBER: case N_OPTMEMBER: case N_INDEX: case N_SLICE: case N_OPTINDEX:
        return exposes_struct(n->a);
    case N_CALL: return is_recv(n) ? exposes_struct(n->l1.items[0]) : exposes_struct(n->a);
    default: return 0;
    }
}
/* head of if/while/for/match: followed by '{' */
static void phead(F *f, Node *n) {
    if (!needs_paren(n, 0) && (lhs_unsafe(n, FOL_LBRACE) || exposes_struct(n))) {
        W(f, "("); pexpr_inner(f, n); W(f, ")"); return;
    }
    pexpr(f, n, 0);
}

/* ═══════════════════════════ patterns ═════════════════════════════════ */
static int pat_qual(F *f, Node *p) {
    /* print a qualified name A.B.Name from source; returns 1 when printed */
    int k = ntok(f, p), j;
    if (k < 0 || tkind(f, k) != FT_ID) return 0;
    j = k;
    while (tkind(f, j + 1) == TK_DOT && tkind(f, j + 2) == FT_ID) j += 2;
    if (j == k || !tis(f, j, p->name->name)) return 0;
    join(f, k, j + 1);
    return 1;
}
static void ppat(F *f, Node *p) {
    int i;
    switch (p->kind) {
    case P_WILD: W(f, "_"); return;
    case P_NONE: W(f, "none"); return;
    case P_LIT: pexpr(f, p->a, PR_UNARY); return;
    case P_RANGE:
        pexpr(f, p->a, PR_UNARY);
        W(f, (p->flags & NF_INCLUSIVE) ? "..=" : "..");
        pexpr(f, p->b, PR_UNARY);
        return;
    case P_TUPLE: {
        int k = ntok(f, p), br = (k >= 0 && tkind(f, k) == TK_LBRACKET) || p->l1.n == 1;
        W(f, br ? "[" : "(");
        for (i = 0; i < p->l1.n; i++) { if (i) W(f, ", "); ppat(f, p->l1.items[i]); }
        W(f, br ? "]" : ")");
        return;
    }
    case P_STRUCT: {
        int k = ntok(f, p), rest = 0, j;
        if (!pat_qual(f, p)) WS(f, p->name);
        if (k >= 0) {
            j = k;
            while (tkind(f, j + 1) == TK_DOT && tkind(f, j + 2) == FT_ID) j += 2;
            if (tkind(f, j + 1) == TK_LBRACE && f->mt[j + 1] > j + 1) {
                int c = f->mt[j + 1], m;
                for (m = j + 2; m < c; m++) if (tkind(f, m) == TK_DOTDOT && f->dp[m] == f->dp[j + 1] + 1) rest = 1;
            }
        }
        if (p->l1.n == 0 && !rest) { W(f, " {}"); return; }
        W(f, " { ");
        for (i = 0; i < p->l1.n; i++) {
            Node *fp = p->l1.items[i];
            if (i) W(f, ", ");
            WS(f, p->syms[i]);
            if (!(fp->kind == P_IDENT && fp->name == p->syms[i] && !(fp->flags & NF_PAREN))) { W(f, ": "); ppat(f, fp); }
        }
        if (rest) W(f, p->l1.n ? ", .." : "..");
        W(f, " }");
        return;
    }
    case P_ENUM:
        if (!pat_qual(f, p)) WS(f, p->name);
        W(f, "(");
        for (i = 0; i < p->l1.n; i++) { if (i) W(f, ", "); ppat(f, p->l1.items[i]); }
        W(f, ")");
        return;
    case P_IDENT:
        if (p->flags & NF_PAREN) {
            if (!pat_qual(f, p)) { W(f, "Self."); WS(f, p->name); }
        } else WS(f, p->name);
        return;
    case P_SOME: case P_OK: case P_ERR:
        W(f, p->kind == P_SOME ? "some(" : p->kind == P_OK ? "ok(" : "err(");
        if (!(p->a->kind == P_WILD && tkind(f, ntok(f, p->a)) == TK_RPAREN)) ppat(f, p->a);
        W(f, ")");
        return;
    case P_OR:
        ppat(f, p->a);
        W(f, " | ");
        ppat(f, p->b);
        return;
    default:
        pexpr(f, p, 0);
        return;
    }
}

/* ═══════════════════════════ blocks & statements ══════════════════════ */
static int contains_block(Node *n) {
    int i;
    if (!n) return 0;
    if (n->kind == N_BLOCK || n->kind == N_MATCH || n->kind == N_IF || n->kind == N_PYBLOCK || n->kind == N_RECEIVE) return 1;
    if (contains_block(n->a) || contains_block(n->b) || contains_block(n->c) || contains_block(n->d)) return 1;
    for (i = 0; i < n->l1.n; i++) if (contains_block(n->l1.items[i])) return 1;
    for (i = 0; i < n->l2.n; i++) if (contains_block(n->l2.items[i])) return 1;
    return 0;
}
/* closing-brace token of a block node, or -1 */
static int block_close(F *f, Node *b) {
    int k = ntok(f, b);
    if (k >= 0 && tkind(f, k) == TK_LBRACE && f->mt[k] > k) return f->mt[k];
    return -1;
}
static int comments_between(F *f, size_t a, size_t b) {
    int i;
    for (i = f->ci; i < f->ncm; i++) {
        if (f->cm[i].used) continue;
        if (f->cm[i].off <= a) continue;
        return f->cm[i].off < b;
    }
    return 0;
}
static int block_inlineable(F *f, Node *b) {
    int c;
    Node *s;
    if (b->l1.n != 1) return 0;
    s = b->l1.items[0];
    if (!(s->kind == N_EXPR || s->kind == N_RETURN || s->kind == N_BREAK || s->kind == N_CONTINUE || s->kind == N_ASSIGN)) return 0;
    if (contains_block(s)) return 0;
    if (f->inl) return 1;
    c = block_close(f, b);
    if (c < 0) return 0;
    if (f->tk[c].line != line_of(f, noff(f, b))) return 0;
    if (comments_between(f, noff(f, b), f->tk[c].s)) return 0;
    return 1;
}
static int last_semi_src(F *f, Node *b) {
    int c = block_close(f, b);
    if (c < 0) return 1;
    return tkind(f, c - 1) == TK_SEMI;
}
static void pblock_inline(F *f, Node *b) {
    int i;
    if (b->l1.n == 0) { W(f, "{}"); return; }
    W(f, "{ ");
    for (i = 0; i < b->l1.n; i++) {
        if (i) W(f, " ");
        pstmt(f, b->l1.items[i], i == b->l1.n - 1, i + 1 < b->l1.n ? b->l1.items[i + 1] : NULL,
              (f->inl && !f->fstr) ? 1 : (i == b->l1.n - 1 ? last_semi_src(f, b) : 1));
    }
    W(f, " }");
}
static void pblock(F *f, Node *b) {
    int sic = f->in_cont;
    if (f->inl) { pblock_inline(f, b); return; }
    if (b->l1.n == 0) {
        int c = block_close(f, b);
        if (f->trial || !(c >= 0 ? comments_between(f, noff(f, b), f->tk[c].s) :
                          (f->ci < f->ncm && f->cm[f->ci].line < b->eline && f->cm[f->ci].off > noff(f, b)))) {
            W(f, "{}");
            return;
        }
    }
    W(f, "{");
    nl(f);
    f->ind++;
    f->in_cont = 0;
    f->blockstart = 1;
    {
        int c = block_close(f, b);
        pbody(f, &b->l1, b, b->eline, c >= 0 ? f->tk[c].s : (size_t)-1);
    }
    f->ind--;
    f->in_cont = sic;
    W(f, "}");
}
static void pblock_expr(F *f, Node *b) {
    if (block_inlineable(f, b)) { pblock_inline(f, b); return; }
    pblock(f, b);
}

/* does statement `s` start with a token that would continue a preceding `}` expression? */
static int starts_dangerous(F *f, Node *s) {
    Node *e, *l;
    int k;
    if (!s) return 0;
    if (s->kind == N_EXPR) e = s->a;
    else if (s->kind == N_ASSIGN) e = s->a->kind == N_TUPLE && s->a->l1.n ? s->a->l1.items[0] : s->a;
    else return 0;
    l = leftmost(e);
    if (src_paren(l)) return 0;
    switch (l->kind) {
    case N_UNARY: return l->op == TK_MINUS || l->op == TK_DOTDOT;
    case N_DEREF: case N_REF: return 1;
    case N_RANGE: return l->a == NULL;
    case N_INT: case N_FLOAT: return prec(l) == PR_UNARY;
    case N_CLOSURE:
        k = ntok(f, l);
        return !(k >= 0 && tis(f, k, "fn"));
    case N_CALL: return is_recv(l);
    default: return 0;
    }
}

static void plet_names(F *f, Node *s) {
    int i, k = ntok(f, s), paren = s->nsyms > 1 && k >= 0 && tkind(f, k + 1) == TK_LPAREN;
    if (s->nsyms == 1 && k >= 0 && tkind(f, k + 1) == TK_LPAREN) paren = 1;
    if (paren) W(f, "(");
    for (i = 0; i < s->nsyms; i++) { if (i) W(f, ", "); WS(f, s->syms[i]); }
    if (paren) W(f, ")");
}

/* print decorator / modifier prefix from source tokens; returns 1 if handled */
static int pprefix(F *f, Node *n, int structfield, int *printed_mods) {
    int k = ntok(f, n), s, i, ndec = 0;
    *printed_mods = 0;
    if (k < 0) return 0;
    s = prefix_tok(f, n, structfield);
    if (s < 0) return 0;
    for (i = s; i < k; i++) if (tkind(f, i) == FT_AT) ndec++;
    if ((n->kind == N_FN || n->kind == N_CLASS) && ndec != n->ndecos) return 0;
    i = s;
    while (i < k) {
        if (tkind(f, i) == FT_AT) {
            int e = i + 1;
            size_t a = f->tk[i].s, b;
            if (tkind(f, e) == TK_LPAREN && f->mt[e] > e) e = f->mt[e] + 1;
            b = f->tk[e - 1].e;
            out_raw(f, f->src + a, b - a);
            {
                int m;
                for (m = 0; m < f->ncm; m++) if (f->cm[m].off >= a && f->cm[m].off < b) f->cm[m].used = 1;
            }
            nl(f);
            i = e;
            continue;
        }
        if (tkind(f, i) == TK_SEMI) { i++; continue; }
        join(f, i, i + 1);
        W(f, " ");
        *printed_mods = 1;
        i++;
    }
    return 1;
}
static void pprefix_fallback(F *f, Node *n) {
    int i;
    for (i = 0; i < n->ndecos; i++) { W(f, "@"); WS(f, n->decos[i]); nl(f); }
}

static void pparam(F *f, Node *p, int closure) {
    int k = ntok(f, p), prefix_var = 0, i;
    if (k >= 0 && (tkind(f, k) == TK_DOTDOT || tkind(f, k) == TK_DOTDOTEQ)) { W(f, ".."); k++; prefix_var = 1; }
    else if (k < 0 && (p->flags & NF_VARIADIC)) { W(f, ".."); prefix_var = 1; }
    if (k >= 0 && (tis(f, k, "var") || tis(f, k, "let"))) { join(f, k, k + 1); W(f, " "); k++; }
    else if (k < 0 && (p->flags & NF_SELFMUT)) W(f, "var ");
    if (k >= 0 && tkind(f, k) == TK_AMP && !strcmp(p->name->name, "self")) W(f, "&");
    if (p->nsyms) {
        W(f, "(");
        for (i = 0; i < p->nsyms; i++) { if (i) W(f, ", "); WS(f, p->syms[i]); }
        W(f, ")");
    } else WS(f, p->name);
    if ((p->flags & NF_VARIADIC) && !prefix_var) W(f, "..");
    if (p->type) { W(f, ": "); ptype(f, p->type); }
    if (p->a) {
        W(f, " = ");
        if (closure) {
            if (needs_paren(p->a, PR_OR) || lhs_unsafe(p->a, TK_PIPE)) { pparen(f, p->a); }
            else pexpr(f, p->a, PR_OR);
        } else pexpr_fol(f, p->a, 0, TK_COMMA);
    }
}

/* type parameters <...> after a fn name, from source */
static void pfn_tparams(F *f, Node *n, int k0, int with_fn) {
    int k, i;
    const char *nm = n->name->name;
    if (k0 >= 0) {
        k = k0 + (with_fn ? 1 : 0);
        if (!strncmp(nm, "operator", 8) && tis(f, k, "operator")) {
            k += 2;
            if (!strcmp(nm, "operator[]") || !strcmp(nm, "operator()")) k++;
        } else if (tis(f, k, nm)) k++;
        else k = -1;
        if (k >= 0 && tkind(f, k) == TK_LT) {
            int depth = 0, j;
            for (j = k; j < f->nt; j++) {
                int kd = tkind(f, j);
                if (kd == TK_LT) depth++;
                else if (kd == TK_GT) depth--;
                else if (kd == TK_RSHIFT) depth -= 2;
                else if (kd == TK_LPAREN || kd == TK_LBRACE || kd == TK_SEMI) break;
                if (depth <= 0) break;
            }
            if (j < f->nt && depth == 0) { join(f, k, j + 1); return; }
        }
    }
    if (n->nsyms) {
        W(f, "<");
        for (i = 0; i < n->nsyms; i++) { if (i) W(f, ", "); WS(f, n->syms[i]); }
        W(f, ">");
    }
}

static void pfn(F *f, Node *n) {
    int k = ntok(f, n), mods = 0, with_fn, i, ptok = -1;
    Ent *e;
    if (!pprefix(f, n, 0, &mods)) {
        pprefix_fallback(f, n);
        mods = 0;
        k = -2;
    }
    if (k < 0) {
        if (n->flags & NF_ABSTRACT) W(f, "abstract ");
        if (n->flags & NF_OVERRIDE) W(f, "override ");
        if (n->flags & NF_STATIC) W(f, "static ");
        if (n->flags & NF_ASYNC) W(f, "async ");
    }
    if (k == -2) k = ntok(f, n);
    with_fn = k < 0 || tis(f, k, "fn");
    if (with_fn) W(f, "fn ");
    WS(f, n->name);
    pfn_tparams(f, n, k, with_fn);
    if (k >= 0) {
        int j;
        for (j = k; j < f->nt && j < k + 64; j++) if (tkind(f, j) == TK_LPAREN) { ptok = j; break; }
    }
    e = ents_new(n->l1.n);
    for (i = 0; i < n->l1.n; i++) { e[i].kind = E_PARAM; e[i].a = n->l1.items[i]; e[i].koff = (size_t)-1; }
    plist(f, "(", ")", e, n->l1.n, ptok, 0);
    free(e);
    if (n->type) { W(f, " -> "); ptype(f, n->type); }
    if (n->flags & NF_HASBODY) {
        Node *b = n->a;
        if (b->l1.n == 1 && b->l1.items[0]->kind == N_RETURN && b->l1.items[0]->line == b->line &&
            b->l1.items[0]->col == b->col && b->l1.items[0]->a) {
            W(f, " => ");
            pexpr(f, b->l1.items[0]->a, 0);
            W(f, ";");
        } else {
            W(f, " ");
            pblock(f, b);
        }
    } else W(f, ";");
}

/* class/struct/... header from source tokens */
static int pheader(F *f, Node *n) {
    int k = ntok(f, n), j, d = 0, ok = 0, m;
    if (k < 0) return 0;
    for (j = k; j < f->nt; j++) {
        int kd = tkind(f, j);
        if (kd == TK_LPAREN || kd == TK_LBRACKET) d++;
        else if (kd == TK_RPAREN || kd == TK_RBRACKET) d--;
        else if (kd == TK_LBRACE && d == 0) break;
        else if (kd == TK_SEMI || kd == TK_RBRACE) return 0;
    }
    if (j >= f->nt) return 0;
    for (m = k; m < j; m++) if (tis(f, m, n->name->name)) ok = 1;
    if (!ok) return 0;
    join(f, k, j);
    return 1;
}

/* closing '}' of the body of a match/receive/class-like node (on its last line) */
static int body_close(F *f, Node *n) {
    int k = ntok(f, n), lo = 0, hi = f->nt, best = -1, i;
    size_t ls;
    if (k < 0 || n->eline < 1 || n->eline > f->nls) return -1;
    ls = f->ls[n->eline - 1];
    while (lo < hi) { int mid = (lo + hi) / 2; if (f->tk[mid].s < ls) lo = mid + 1; else hi = mid; }
    for (i = lo; i < f->nt && f->tk[i].line == n->eline; i++) {
        if (f->tk[i].kind == TK_RBRACE && f->mt[i] > k && (best < 0 || f->mt[i] < f->mt[best])) best = i;
    }
    return best;
}
static void release_close(F *f, Node *n) {
    int c = body_close(f, n);
    if (c >= 0) release(f, f->tk[c].s);
    else release_line(f, n->eline);
}
static int body_has_comments(F *f, Node *n) {
    int c = body_close(f, n);
    if (f->trial) return 0;
    if (c >= 0) return comments_between(f, f->tk[f->mt[c]].s, f->tk[c].s);
    return f->ci < f->ncm && f->cm[f->ci].line < n->eline;
}
static int pos_cmp(Node *a, Node *b) {
    if (a->line != b->line) return a->line < b->line ? -1 : 1;
    if (a->col != b->col) return a->col < b->col ? -1 : 1;
    return 0;
}

static void pfield(F *f, Node *fl, int owner) {
    int k = ntok(f, fl), mods = 0;
    if (!pprefix(f, fl, owner == N_STRUCT, &mods)) mods = 0;
    if (owner == N_CLASS || owner == N_ACTOR) {
        if (k >= 0 && (tis(f, k, "var") || tis(f, k, "let") || tis(f, k, "const"))) { join(f, k, k + 1); W(f, " "); }
        else if (k < 0) {
            if ((fl->flags & NF_STATIC) && !(fl->flags & NF_MUTABLE)) W(f, "const ");
            else { if (fl->flags & NF_STATIC) W(f, "static "); W(f, (fl->flags & NF_MUTABLE) ? "var " : "let "); }
        }
    }
    WS(f, fl->name);
    if (fl->type) { W(f, ": "); ptype(f, fl->type); }
    if (fl->a) { W(f, " = "); pexpr_fol(f, fl->a, 0, TK_COMMA); }
    W(f, (owner == N_CLASS || owner == N_ACTOR) ? ";" : ",");
}

static void pvariant(F *f, Node *v) {
    int i;
    WS(f, v->name);
    if (v->flags & NF_PAREN) {
        W(f, " { ");
        for (i = 0; i < v->l1.n; i++) {
            Node *fl = v->l1.items[i];
            if (i) W(f, ", ");
            WS(f, fl->name);
            if (fl->type) { W(f, ": "); ptype(f, fl->type); }
            if (fl->a) { W(f, " = "); pexpr_fol(f, fl->a, 0, TK_COMMA); }
        }
        W(f, v->l1.n ? " }" : "}");
    } else if (v->l1.n) {
        W(f, "(");
        for (i = 0; i < v->l1.n; i++) { if (i) W(f, ", "); ptype(f, v->l1.items[i]->type); }
        W(f, ")");
    } else {
        int k = ntok(f, v);
        if (k >= 0 && tkind(f, k + 1) == TK_LPAREN) W(f, "()");
    }
    if (v->a) { W(f, " = "); pexpr_fol(f, v->a, 0, TK_COMMA); }
    W(f, ",");
}

/* members of class/struct/enum/... in source order */
static void pmembers(F *f, Node *n) {
    int nm = n->l1.n + n->l2.n, i, a = 0, b = 0;
    Node **items = (Node **)malloc(sizeof(Node *) * (size_t)(nm ? nm : 1));
    for (i = 0; i < nm; i++) {
        if (a < n->l1.n && (b >= n->l2.n || pos_cmp(n->l1.items[a], n->l2.items[b]) <= 0)) items[i] = n->l1.items[a++];
        else items[i] = n->l2.items[b++];
    }
    if (nm == 0 && !body_has_comments(f, n)) { W(f, " {}"); free(items); return; }
    W(f, " {");
    nl(f);
    f->ind++;
    f->blockstart = 1;
    for (i = 0; i < nm; i++) {
        Node *m = items[i];
        size_t st = node_start(f, m);
        if (m->kind == N_FIELD && n->kind == N_STRUCT) {
            int pk = prefix_tok(f, m, 1);
            if (pk >= 0 && f->tk[pk].s < st) st = f->tk[pk].s;
        }
        release(f, st);
        if (!f->blockstart && blank_before(f, st)) blank(f);
        if (m->kind == N_FN) pfn(f, m);
        else if (m->kind == N_VARIANT) pvariant(f, m);
        else pfield(f, m, n->kind);
        f->blockstart = 0;
        nl(f);
    }
    release_close(f, n);
    f->ind--;
    W(f, "}");
    free(items);
}

static void pclasslike(F *f, Node *n) {
    int mods = 0, i;
    if (!pprefix(f, n, 0, &mods)) pprefix_fallback(f, n);
    if (!pheader(f, n)) {
        switch (n->kind) {
        case N_CLASS: if (n->flags & NF_ABSTRACT) W(f, "abstract "); W(f, "class "); break;
        case N_ACTOR: W(f, "actor "); break;
        case N_STRUCT: W(f, "struct "); break;
        case N_ENUM: W(f, "enum "); break;
        case N_INTERFACE: W(f, "interface "); break;
        case N_IMPL: W(f, "impl "); break;
        default: break;
        }
        if (n->kind == N_IMPL && n->str) { W(f, n->str); W(f, " for "); }
        WS(f, n->name);
        if (n->nsyms) {
            W(f, "<");
            for (i = 0; i < n->nsyms; i++) { if (i) W(f, ", "); WS(f, n->syms[i]); }
            W(f, ">");
        }
        if (n->kind != N_IMPL && n->str) { W(f, " extends "); W(f, n->str); }
        if (n->l3.n) {
            W(f, n->kind == N_INTERFACE ? " extends " : " implements ");
            for (i = 0; i < n->l3.n; i++) { if (i) W(f, ", "); WS(f, n->l3.items[i]->name); }
        }
    }
    pmembers(f, n);
}

static void parms(F *f, Node *n, NodeList *arms, int receive) {
    int i;
    if (f->inl) {
        W(f, " { ");
        for (i = 0; i < arms->n; i++) {
            Node *arm = arms->items[i];
            if (i) W(f, " ");
            ppat(f, arm->a);
            if (arm->b) { W(f, " if "); pexpr_fol(f, arm->b, 0, TK_FATARROW); }
            arrow_record(f, arm);
            W(f, " => ");
            if (arm->c->kind == N_BLOCK) pblock(f, arm->c);
            else if (!receive && (arm->c->kind == N_RETURN || arm->c->kind == N_BREAK || arm->c->kind == N_CONTINUE)) pstmt(f, arm->c, 0, NULL, 1);
            else { if (starts_with_brace(arm->c)) { pparen(f, arm->c); } else pexpr_fol(f, arm->c, 0, TK_COMMA); W(f, ","); }
        }
        W(f, " }");
        return;
    }
    if (arms->n == 0 && !body_has_comments(f, n)) { W(f, " {}"); return; }
    W(f, " {");
    nl(f);
    {
        int sic = f->in_cont;
        f->ind++;
        f->in_cont = 0;
        f->blockstart = 1;
        for (i = 0; i < arms->n; i++) {
            Node *arm = arms->items[i];
            size_t st = node_start(f, arm->a);
            release(f, st);
            if (!f->blockstart && blank_before(f, st)) blank(f);
            ppat(f, arm->a);
            if (arm->b) { W(f, " if "); pexpr_fol(f, arm->b, 0, TK_FATARROW); }
            arrow_record(f, arm);
            W(f, " => ");
            if (arm->c->kind == N_BLOCK) pblock(f, arm->c);
            else if (!receive && (arm->c->kind == N_RETURN || arm->c->kind == N_BREAK || arm->c->kind == N_CONTINUE)) pstmt(f, arm->c, 0, NULL, 1);
            else {
                if (starts_with_brace(arm->c)) { pparen(f, arm->c); }
                else pexpr_fol(f, arm->c, 0, TK_COMMA);
                W(f, ",");
            }
            f->blockstart = 0;
            nl(f);
        }
        release_close(f, n);
        f->ind--;
        f->in_cont = sic;
    }
    W(f, "}");
}

static void pmatch(F *f, Node *n) {
    W(f, "match ");
    phead(f, n->a);
    parms(f, n, &n->l1, 0);
}
static void preceive(F *f, Node *n) {
    W(f, "receive");
    if (n->a) { W(f, " timeout "); phead(f, n->a); }
    parms(f, n, &n->l1, 1);
}

static int if_inlineable(F *f, Node *n) {
    int i;
    if (!block_inlineable(f, n->b)) return 0;
    for (i = 0; i < n->l1.n; i++) if (!block_inlineable(f, n->l1.items[i]->b)) return 0;
    if (n->c && !block_inlineable(f, n->c)) return 0;
    return 1;
}
static void pif(F *f, Node *n, int expr) {
    int i, inl = expr && if_inlineable(f, n);
    W(f, "if ");
    phead(f, n->a);
    W(f, " ");
    if (inl) pblock_inline(f, n->b); else pblock(f, n->b);
    for (i = 0; i < n->l1.n; i++) {
        Node *ei = n->l1.items[i];
        W(f, " else if ");
        phead(f, ei->a);
        W(f, " ");
        if (inl) pblock_inline(f, ei->b); else pblock(f, ei->b);
    }
    if (n->c) {
        W(f, " else ");
        if (inl) pblock_inline(f, n->c); else pblock(f, n->c);
    }
}

static void plabel(F *f, Node *n) {
    int k, own;
    if (!n->ndecos) return;
    k = ntok(f, n);
    own = k >= 2 && f->tk[k].line > f->tk[prefix_tok(f, n, 0)].line;
    WS(f, n->decos[n->ndecos - 1]);
    W(f, ":");
    if (own && !f->inl) nl(f); else W(f, " ");
}

static void psimple_nosemi(F *f, Node *s) {
    /* for-loop init/step: statement without trailing ';' */
    SB tmp, *save = f->o;
    int scol = f->col, sbol = f->bol;
    sb_init(&tmp);
    f->o = &tmp;
    f->bol = 0;
    pstmt(f, s, 0, NULL, 1);
    f->o = save; f->col = scol; f->bol = sbol;
    if (tmp.len && tmp.buf[tmp.len - 1] == ';') tmp.len--;
    out_raw(f, tmp.buf ? tmp.buf : "", tmp.len);
    sb_free(&tmp);
}

static void pstmt(F *f, Node *s, int last, Node *next, int semi_src) {
    int i, mods;
    switch (s->kind) {
    case N_LET: case N_CONST: {
        int k = ntok(f, s);
        if (!pprefix(f, s, 0, &mods)) mods = 0;
        if (s->kind == N_CONST) W(f, "const ");
        else if (k >= 0 && (tis(f, k, "let") || tis(f, k, "var"))) { join(f, k, k + 1); W(f, " "); }
        else W(f, (s->flags & NF_MUTABLE) ? "var " : "let ");
        plet_names(f, s);
        if (s->type) { W(f, ": "); ptype(f, s->type); }
        if (s->a) { W(f, " = "); pexpr_fol(f, s->a, 0, TK_SEMI); }
        W(f, ";");
        return;
    }
    case N_ASSIGN: {
        Node *t = s->a, *v = s->b;
        if (t->kind == N_TUPLE) {
            for (i = 0; i < t->l1.n; i++) { if (i) W(f, ", "); pexpr_fol(f, t->l1.items[i], 0, TK_COMMA); }
        } else pexpr_fol(f, t, 0, TK_EQ);
        W(f, " ");
        W(f, tok_op_str(s->op));
        W(f, " ");
        if (v->kind == N_TUPLE && !src_paren(v) && t->kind == N_TUPLE && v->l1.n > 1) {
            int k = ntok(f, v);
            if (k >= 0 && tkind(f, k) == TK_LPAREN) pexpr(f, v, 0);
            else for (i = 0; i < v->l1.n; i++) { if (i) W(f, ", "); pexpr_fol(f, v->l1.items[i], 0, TK_COMMA); }
        } else pexpr_fol(f, v, 0, TK_SEMI);
        W(f, ";");
        return;
    }
    case N_EXPR: {
        Node *e = s->a;
        int blockish = (e->kind == N_MATCH || e->kind == N_IF || e->kind == N_BLOCK) && !src_paren(e), semi;
        if (e->kind == N_IF && !src_paren(e)) pif(f, e, 0);
        else pexpr_fol(f, e, 0, TK_SEMI);
        if (f->inl) semi = !last || semi_src || !blockish ? 1 : 0;
        else if (last) semi = semi_src;
        else if (blockish) semi = starts_dangerous(f, next);
        else semi = 1;
        if (f->inl && !last) semi = 1;
        if (semi) W(f, ";");
        return;
    }
    case N_RETURN:
        W(f, "return");
        if (s->a) {
            Node *v = s->a;
            W(f, " ");
            if (v->kind == N_TUPLE && !src_paren(v) && v->l1.n > 1 && v->line == s->line && v->col == s->col) {
                for (i = 0; i < v->l1.n; i++) { if (i) W(f, ", "); pexpr_fol(f, v->l1.items[i], 0, TK_COMMA); }
            } else pexpr_fol(f, v, 0, TK_SEMI);
        }
        W(f, ";");
        return;
    case N_BREAK: case N_CONTINUE:
        W(f, s->kind == N_BREAK ? "break" : "continue");
        if (s->name) { W(f, " "); WS(f, s->name); }
        W(f, ";");
        return;
    case N_DEFER: case N_GO:
        W(f, s->kind == N_DEFER ? "defer " : "go ");
        if (s->a->kind == N_BLOCK) pblock(f, s->a);
        else {
            if (starts_with_brace(s->a)) { pparen(f, s->a); }
            else pexpr_fol(f, s->a, 0, TK_SEMI);
            W(f, ";");
        }
        return;
    case N_IF: pif(f, s, 0); return;
    case N_WHILE:
        plabel(f, s);
        W(f, "while ");
        phead(f, s->a);
        W(f, " ");
        pblock(f, s->b);
        return;
    case N_DOWHILE:
        plabel(f, s);
        W(f, "do ");
        pblock(f, s->b);
        W(f, " while ");
        pexpr_fol(f, s->a, 0, TK_SEMI);
        W(f, ";");
        return;
    case N_FORIN: {
        int k = ntok(f, s), paren = k >= 0 && tkind(f, k + 1) == TK_LPAREN;
        plabel(f, s);
        W(f, "for ");
        if (paren) W(f, "(");
        for (i = 0; i < s->nsyms; i++) { if (i) W(f, ", "); WS(f, s->syms[i]); }
        if (paren) W(f, ")");
        W(f, " in ");
        phead(f, s->a);
        W(f, " ");
        pblock(f, s->b);
        return;
    }
    case N_FORC:
        plabel(f, s);
        W(f, "for (");
        if (s->a) psimple_nosemi(f, s->a);
        W(f, ";");
        if (s->b) { W(f, " "); pexpr_fol(f, s->b, 0, TK_SEMI); }
        W(f, ";");
        if (s->c) {
            W(f, " ");
            if (s->c->kind == N_ASSIGN) psimple_nosemi(f, s->c);
            else pexpr_fol(f, s->c, 0, TK_RPAREN);
        }
        W(f, ") ");
        pblock(f, s->d);
        return;
    case N_UNSAFE: W(f, "unsafe "); pblock(f, s->a); return;
    case N_RECEIVE: preceive(f, s); return;
    case N_PYBLOCK:
        W(f, "pyblock {");
        out_raw(f, s->str ? s->str : "", s->slen);
        W(f, "}");
        return;
    case N_FN: pfn(f, s); return;
    case N_CLASS: case N_STRUCT: case N_IMPL: case N_INTERFACE: case N_ENUM: case N_ACTOR:
        pclasslike(f, s);
        return;
    case N_IMPORT:
        if (!pprefix(f, s, 0, &mods)) mods = 0;
        W(f, "import ");
        if (s->lit.t == T_STR) { out_raw(f, AS_STR(s->lit)->data, (size_t)AS_STR(s->lit)->len); W(f, " "); }
        if (s->flags & NF_PAREN) W(f, s->str);
        else { W(f, "\""); esc_put(f, s->str, strlen(s->str), 0); W(f, "\""); }
        if (s->name) { W(f, " as "); WS(f, s->name); }
        W(f, ";");
        return;
    case N_MODULE:
        if (!pprefix(f, s, 0, &mods)) mods = 0;
        W(f, "module ");
        WS(f, s->name);
        W(f, " ");
        pblock(f, s->a);
        return;
    case N_MACRO:
        if (!pprefix(f, s, 0, &mods)) mods = 0;
        W(f, "macro ");
        WS(f, s->name);
        W(f, "(");
        for (i = 0; i < s->nsyms; i++) { if (i) W(f, ", "); WS(f, s->syms[i]); }
        W(f, ") ");
        pblock_expr(f, s->a);
        return;
    case N_BLOCK: pblock(f, s); return;
    default:
        pexpr(f, s, 0);
        W(f, ";");
        return;
    }
}

/* statements of a block / program, with comments and blank lines */
static void pbody(F *f, NodeList *l, Node *blk, int close_line, size_t close_off) {
    int i, semi_last = blk ? last_semi_src(f, blk) : 1;
    for (i = 0; i < l->n; i++) {
        Node *s = l->items[i];
        size_t st = node_start(f, s);
        release(f, st);
        if (!f->blockstart && blank_before(f, st)) blank(f);
        pstmt(f, s, i == l->n - 1, i + 1 < l->n ? l->items[i + 1] : NULL, i == l->n - 1 ? semi_last : 1);
        f->blockstart = 0;
        nl(f);
    }
    f->blockstart = 0;
    if (close_off != (size_t)-1) release(f, close_off);
    else if (close_line > 0) release_line(f, close_line);
}

/* Align runs of trailing comments on consecutive lines when the source had
   them aligned in one column (keeps the author's layout, stays idempotent). */
static int tr_cmp(const void *a, const void *b) {
    const TrRec *x = (const TrRec *)a, *y = (const TrRec *)b;
    return x->off < y->off ? -1 : x->off > y->off ? 1 : 0;
}
static void align_trailing(F *f, SB *o) {
    int i, j, kind, *pad, *idx, ni;
    SB out;
    size_t pos = 0;
    if (f->ntr < 2) return;
    qsort(f->tr, (size_t)f->ntr, sizeof(TrRec), tr_cmp);
    pad = (int *)calloc((size_t)f->ntr, sizeof(int));
    idx = (int *)malloc(sizeof(int) * (size_t)f->ntr);
    for (kind = 0; kind < 2; kind++) {
        ni = 0;
        for (i = 0; i < f->ntr; i++) if (f->tr[i].kind == kind) idx[ni++] = i;
        for (i = 0; i < ni; ) {
            int maxw = 0, target, k;
            j = i;
            for (;;) {
                size_t a, b, q;
                int nl = 0;
                TrRec *r0 = &f->tr[idx[j]], *r1;
                if (j + 1 >= ni) break;
                r1 = &f->tr[idx[j + 1]];
                if (r1->scol != f->tr[idx[i]].scol || r1->sline != r0->sline + 1) break;
                a = r0->off; b = r1->off;
                for (q = a; q < b; q++) if (o->buf[q] == '\n') nl++;
                if (nl != 1) break;
                j++;
            }
            if (j > i) {
                for (k = i; k <= j; k++) {
                    size_t ls = f->tr[idx[k]].off, q;
                    int w = 0;
                    while (ls > 0 && o->buf[ls - 1] != '\n') ls--;
                    for (q = ls; q < f->tr[idx[k]].off; q++) if (((unsigned char)o->buf[q] & 0xC0) != 0x80) w++;
                    pad[idx[k]] = w;
                    if (w > maxw) maxw = w;
                }
                target = f->tr[idx[i]].scol - 1;
                if (target < maxw + 1) target = maxw + 1;
                for (k = i; k <= j; k++) pad[idx[k]] = target - pad[idx[k]] - 1;
            }
            i = j + 1;
        }
    }
    sb_init(&out);
    for (i = 0; i < f->ntr; i++) {
        size_t off = f->tr[i].off;
        int k;
        if (off < pos || off > o->len) continue;
        sb_put(&out, o->buf + pos, off - pos);
        for (k = 0; k < pad[i]; k++) sb_putc(&out, ' ');
        pos = off;
    }
    sb_put(&out, o->buf + pos, o->len - pos);
    free(pad);
    free(idx);
    sb_free(o);
    *o = out;
}

/* ═══════════════════════════ AST comparison ═══════════════════════════ */
static void dump_type(SB *b, TypeAnn *t) {
    int i;
    if (!t) { sb_puts(b, "~"); return; }
    sb_printf(b, "T(%s,%d%d%d%d,%lld", t->name ? t->name->name : "", t->nullable, t->pointer, t->ref, t->array, (long long)t->array_size);
    for (i = 0; i < t->nparams; i++) { sb_putc(b, ','); dump_type(b, t->params[i]); }
    sb_putc(b, ')');
}
static void dump_node(SB *b, Node *n) {
    int i, fl;
    if (!n) { sb_puts(b, "~"); return; }
    fl = n->flags;
    if (!(n->kind == P_IDENT || n->kind == N_IMPORT || n->kind == N_VARIANT)) fl &= ~NF_PAREN;
    sb_printf(b, "(%d,%d,%d", n->kind, n->op, fl);
    if (n->name) sb_printf(b, ",n=%s", n->name->name);
    if (n->str) { sb_puts(b, ",s="); sb_put(b, n->str, n->kind == N_PYBLOCK || n->kind == N_FPART ? n->slen : strlen(n->str)); }
    switch (n->lit.t) {
    case T_INT: case T_BOOL: sb_printf(b, ",i=%lld", (long long)n->lit.u.i); break;
    case T_FLOAT: { uint64_t u; memcpy(&u, &n->lit.u.f, 8); sb_printf(b, ",f=%llx", (unsigned long long)u); break; }
    case T_STR: sb_puts(b, ",l="); sb_put(b, AS_STR(n->lit)->data, (size_t)AS_STR(n->lit)->len); sb_printf(b, "#%lld", (long long)AS_STR(n->lit)->len); break;
    default: break;
    }
    for (i = 0; i < n->nsyms; i++) sb_printf(b, ",y=%s", n->syms[i]->name);
    for (i = 0; i < n->ndecos; i++) sb_printf(b, ",d=%s", n->decos[i]->name);
    if (n->type) { sb_putc(b, ','); dump_type(b, n->type); }
    sb_putc(b, ',');
    dump_node(b, n->a); dump_node(b, n->b); dump_node(b, n->c); dump_node(b, n->d);
    sb_putc(b, '[');
    for (i = 0; i < n->l1.n; i++) dump_node(b, n->l1.items[i]);
    sb_puts(b, "][");
    for (i = 0; i < n->l2.n; i++) dump_node(b, n->l2.items[i]);
    sb_puts(b, "][");
    for (i = 0; i < n->l3.n; i++) dump_node(b, n->l3.items[i]);
    sb_puts(b, "])");
}
static int cmp_str(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }
static int same_comments(Program *a, Program *b) {
    const char **x, **y;
    int i, ok = 1;
    if (a->ncomments != b->ncomments) return 0;
    if (!a->ncomments) return 1;
    x = (const char **)malloc(sizeof(char *) * (size_t)a->ncomments);
    y = (const char **)malloc(sizeof(char *) * (size_t)b->ncomments);
    for (i = 0; i < a->ncomments; i++) { x[i] = a->comments[i].text; y[i] = b->comments[i].text; }
    qsort(x, (size_t)a->ncomments, sizeof(char *), cmp_str);
    qsort(y, (size_t)b->ncomments, sizeof(char *), cmp_str);
    for (i = 0; i < a->ncomments; i++) if (strcmp(x[i], y[i])) { ok = 0; break; }
    free(x); free(y);
    return ok;
}

/* ═══════════════════════════ entry point ══════════════════════════════ */
static void fail(Diag *err, const char *file, const char *msg) {
    if (!err) return;
    memset(err, 0, sizeof *err);
    err->severity = "error";
    err->code = "fmt-internal";
    err->message = wk_strdup(msg);
    err->hint = wk_strdup("the file was left unchanged; please report this formatter bug");
    err->file = file;
    err->line = 1;
    err->col = 1;
}

int fmt_source(const char *src, size_t len, const char *file, SB *out, Diag *err) {
    Program *p, *q;
    F f;
    SB o;
    int i;
    size_t shebang = 0;
    if (err) memset(err, 0, sizeof *err);
    p = parse_program(src, len, file, 1, err);
    if (!p) return -1;
    memset(&f, 0, sizeof f);
    f.src = src;
    f.len = len;
    /* line starts */
    {
        int cap = 64;
        size_t k;
        f.ls = (size_t *)malloc(sizeof(size_t) * (size_t)cap);
        f.ls[f.nls++] = 0;
        for (k = 0; k < len; k++) {
            if (src[k] == '\n') {
                if (f.nls == cap) { cap *= 2; f.ls = (size_t *)realloc(f.ls, sizeof(size_t) * (size_t)cap); }
                f.ls[f.nls++] = k + 1;
            }
        }
    }
    lex_source(&f);
    f.ncm = p->ncomments;
    f.cm = (Cm *)calloc((size_t)(f.ncm ? f.ncm : 1), sizeof(Cm));
    for (i = 0; i < f.ncm; i++) {
        Comment *c = &p->comments[i];
        Cm *m = &f.cm[i];
        int lo = 0, hi = f.nt;
        m->off = off_of(&f, c->line, c->col);
        if (m->off == (size_t)-1) m->off = 0;
        m->line = c->line;
        m->own = c->own_line;
        m->text = c->text;
        while (lo < hi) { int mid = (lo + hi) / 2; if (f.tk[mid].s < m->off) lo = mid + 1; else hi = mid; }
        m->depth = f.dp[lo];
    }
    sb_init(&o);
    f.o = &o;
    f.main = &o;
    f.bol = 1;
    f.blockstart = 1;
    f.lc_at = (size_t)-1;
    f.own_nl = (size_t)-1;
    if (len >= 2 && src[0] == '#' && src[1] == '!') {
        while (shebang < len && src[shebang] != '\n') shebang++;
        sb_put(&o, src, shebang);
        sb_putc(&o, '\n');
        f.blockstart = 0;
        if (line_blank(&f, 2)) sb_putc(&o, '\n');
        f.blockstart = 1;
    }
    pbody(&f, &p->root->l1, NULL, 0, (size_t)-1);
    f.blockstart = 0;
    release(&f, (size_t)-2);
    if (f.npend || f.nafter) nl(&f);
    align_trailing(&f, &o);
    /* exactly one trailing newline */
    while (o.len && (o.buf[o.len - 1] == '\n' || o.buf[o.len - 1] == ' ')) o.len--;
    if (o.len) sb_putc(&o, '\n');
    if (!o.buf) { sb_putc(&o, '\0'); o.len = 0; }
    free(f.ls); free(f.tk); free(f.mt); free(f.dp); free(f.cm); free(f.pend); free(f.after); free(f.tr);

    /* safety net: the output must parse to the same program with the same comments */
    {
        Diag d2;
        q = parse_program(o.buf, o.len, file, 1, &d2);
        if (!q) {
            char msg[600];
            snprintf(msg, sizeof msg, "internal error: formatted output does not parse (line %d: %s)", d2.line, d2.message ? d2.message : "?");
            free(d2.message);
            fail(err, file, msg);
            sb_free(&o);
            return -1;
        }
        {
            SB da, db;
            int same;
            sb_init(&da); sb_init(&db);
            dump_node(&da, p->root);
            dump_node(&db, q->root);
            same = da.len == db.len && !memcmp(da.buf, db.buf, da.len);
            sb_free(&da); sb_free(&db);
            if (!same) { fail(err, file, "internal error: formatting would change the program's meaning"); sb_free(&o); return -1; }
            if (!same_comments(p, q)) { fail(err, file, "internal error: formatting would lose or alter a comment"); sb_free(&o); return -1; }
        }
    }
    sb_put(out, o.buf, o.len);
    sb_free(&o);
    return 0;
}
