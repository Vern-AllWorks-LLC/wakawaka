/* parser.c — lexer and recursive-descent parser for WakaWaka. */
#include "waka.h"
#include <ctype.h>
#include <math.h>
#include <errno.h>

/* ═══════════════════════════ tokens ═══════════════════════════════════ */
typedef struct Part { int is_expr; char *text; size_t len; int line, col; } Part;
typedef struct Token {
    int kind;
    int line, col;
    size_t pos, end;
    Sym *sym;
    int64_t i;
    double f;
    char *s; size_t slen;
    Part *parts; int nparts;
} Token;

typedef struct Lexer {
    const char *src; size_t len, pos;
    int line, col;
    const char *file;
    Token *toks; int ntoks, cap;
    Comment *comments; int ncom, capcom;
    int keep_comments;
    int last_tok_line;
    Diag *err;
    jmp_buf *jb;
} Lexer;

static const char *KEYWORDS[] = {
    "let", "var", "const", "fn", "class", "struct", "impl", "interface", "enum", "if", "else", "while",
    "for", "do", "match", "return", "break", "continue", "import", "as", "in", "go", "chan", "async",
    "await", "defer", "unsafe", "abstract", "extends", "override", "module", "macro", "true", "false",
    "none", "some", "ok", "err", "pub", "priv", "static", "new", "self", "super", "and", "or", "not",
    "is", "pyblock", "actor", "spawn", "receive", "comptime", NULL
};
static Sym *KW[64];
static int nkw;
static Sym *K_let, *K_var, *K_const, *K_fn, *K_class, *K_struct, *K_impl, *K_interface, *K_enum, *K_if,
    *K_else, *K_while, *K_for, *K_do, *K_match, *K_return, *K_break, *K_continue, *K_import, *K_as, *K_in,
    *K_go, *K_chan, *K_async, *K_await, *K_defer, *K_unsafe, *K_abstract, *K_extends, *K_override,
    *K_module, *K_macro, *K_some, *K_ok, *K_err, *K_pub, *K_priv, *K_static, *K_new, *K_self, *K_super,
    *K_and, *K_or, *K_not, *K_is, *K_pyblock, *K_actor, *K_spawn, *K_receive, *K_comptime,
    *I_implements, *I_timeout, *I_operator, *I_python, *I_js, *I_c, *I_cpp, *I_java, *I_swift, *I_sizeof,
    *I_drop, *I_chan;

static void kw_init(void) {
    int i;
    if (nkw) return;
    for (i = 0; KEYWORDS[i]; i++) KW[nkw++] = sym_c(KEYWORDS[i]);
#define K(x) K_##x = sym_c(#x)
    K(let); K(var); K(const); K(fn); K(class); K(struct); K(impl); K(interface); K(enum); K(if);
    K(else); K(while); K(for); K(do); K(match); K(return); K(break); K(continue); K(import); K(as); K(in);
    K(go); K(chan); K(async); K(await); K(defer); K(unsafe); K(abstract); K(extends); K(override);
    K(module); K(macro); K(some); K(ok); K(err); K(pub); K(priv); K(static); K(new); K(self); K(super);
    K(and); K(or); K(not); K(is); K(pyblock); K(actor); K(spawn); K(receive); K(comptime);
#undef K
    I_implements = sym_c("implements"); I_timeout = sym_c("timeout"); I_operator = sym_c("operator");
    I_python = sym_c("python"); I_js = sym_c("js"); I_c = sym_c("c"); I_cpp = sym_c("cpp");
    I_java = sym_c("java"); I_swift = sym_c("swift"); I_sizeof = sym_c("sizeof"); I_drop = sym_c("drop");
    I_chan = sym_c("chan");
}

static int is_keyword(Sym *s) {
    int i;
    for (i = 0; i < nkw; i++) if (KW[i] == s) return 1;
    return 0;
}

static PLAT_NORETURN void lex_fail(Lexer *L, int line, int col, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (L->err) {
        L->err->severity = "error";
        L->err->code = "syntax";
        L->err->message = wk_strdup(buf);
        L->err->file = L->file;
        L->err->line = line;
        L->err->col = col;
    }
    longjmp(*L->jb, 1);
}

static int cur(Lexer *L) { return L->pos < L->len ? (unsigned char)L->src[L->pos] : 0; }
static int peekc(Lexer *L, size_t o) { return L->pos + o < L->len ? (unsigned char)L->src[L->pos + o] : 0; }
static int adv(Lexer *L) {
    int c = (unsigned char)L->src[L->pos++];
    if (c == '\n') { L->line++; L->col = 1; } else if ((c & 0xC0) != 0x80) L->col++;
    return c;
}
static int is_id_start(int c) { return isalpha(c) || c == '_' || c >= 0x80; }
static int is_id_char(int c) { return isalnum(c) || c == '_' || c >= 0x80; }

static Token *push_tok(Lexer *L, int kind, int line, int col, size_t pos) {
    Token *t;
    if (L->ntoks == L->cap) {
        L->cap = L->cap ? L->cap * 2 : 1024;
        L->toks = (Token *)realloc(L->toks, sizeof(Token) * L->cap);
    }
    t = &L->toks[L->ntoks++];
    memset(t, 0, sizeof *t);
    t->kind = kind; t->line = line; t->col = col; t->pos = pos;
    L->last_tok_line = line;
    return t;
}

static void add_comment(Lexer *L, int line, int col, size_t start, size_t end, int own_line) {
    Comment *c;
    if (!L->keep_comments) return;
    if (L->ncom == L->capcom) {
        L->capcom = L->capcom ? L->capcom * 2 : 64;
        L->comments = (Comment *)realloc(L->comments, sizeof(Comment) * L->capcom);
    }
    c = &L->comments[L->ncom++];
    c->line = line; c->col = col; c->own_line = own_line;
    c->text = wk_strndup(L->src + start, end - start);
}

static void skip_ws(Lexer *L) {
    for (;;) {
        int c = cur(L);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { adv(L); continue; }
        if (c == '/' && peekc(L, 1) == '/') {
            int line = L->line, col = L->col, own = L->last_tok_line != line || L->ntoks == 0;
            size_t s = L->pos;
            while (L->pos < L->len && cur(L) != '\n') adv(L);
            {
                size_t e = L->pos;
                while (e > s && (L->src[e - 1] == '\r' || L->src[e - 1] == ' ')) e--;
                add_comment(L, line, col, s, e, own);
            }
            continue;
        }
        if (c == '/' && peekc(L, 1) == '*') {
            int line = L->line, col = L->col, own = L->last_tok_line != line || L->ntoks == 0;
            size_t s = L->pos;
            adv(L); adv(L);
            while (L->pos < L->len && !(cur(L) == '*' && peekc(L, 1) == '/')) adv(L);
            if (L->pos >= L->len) lex_fail(L, line, col, "unterminated block comment");
            adv(L); adv(L);
            add_comment(L, line, col, s, L->pos, own);
            continue;
        }
        if (c == '#' && peekc(L, 1) == '!' && L->pos == 0) {
            while (L->pos < L->len && cur(L) != '\n') adv(L);
            continue;
        }
        break;
    }
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void put_utf8(SB *b, uint32_t cp) {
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

/* one (possibly escaped) character into b */
static void lex_escape(Lexer *L, SB *b) {
    int c = cur(L), e;
    if (c != '\\') { sb_putc(b, (char)adv(L)); return; }
    adv(L);
    if (L->pos >= L->len) { sb_putc(b, '\\'); return; }
    e = adv(L);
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
    case '\n': break;   /* line continuation */
    case 'x': {
        int h1 = hexval(peekc(L, 0)), h2 = hexval(peekc(L, 1));
        if (h1 >= 0 && h2 >= 0) { adv(L); adv(L); put_utf8(b, (uint32_t)(h1 * 16 + h2)); }
        else { sb_putc(b, '\\'); sb_putc(b, 'x'); }
        break;
    }
    case 'u': {
        uint32_t cp = 0;
        int n = 0;
        if (cur(L) == '{') {
            adv(L);
            while (hexval(cur(L)) >= 0 && n < 8) { cp = cp * 16 + (uint32_t)hexval(adv(L)); n++; }
            if (cur(L) == '}') adv(L);
            put_utf8(b, cp);
        } else {
            size_t save = L->pos;
            while (n < 4 && hexval(cur(L)) >= 0) { cp = cp * 16 + (uint32_t)hexval(adv(L)); n++; }
            if (n == 4) put_utf8(b, cp);
            else { L->pos = save; sb_putc(b, '\\'); sb_putc(b, 'u'); }
        }
        break;
    }
    default: sb_putc(b, '\\'); put_utf8(b, (uint32_t)e); break;
    }
}

static void lex_string(Lexer *L, int line, int col, size_t pos, int raw) {
    SB b;
    Token *t;
    sb_init(&b);
    adv(L); /* opening quote */
    while (L->pos < L->len && cur(L) != '"') {
        if (raw) sb_putc(&b, (char)adv(L));
        else lex_escape(L, &b);
    }
    if (cur(L) != '"') { sb_free(&b); lex_fail(L, line, col, "unterminated string literal"); }
    adv(L);
    t = push_tok(L, TK_STR, line, col, pos);
    t->slen = b.len;
    t->s = sb_take(&b);
}

static void add_part(Part **parts, int *n, int *cap, int is_expr, const char *s, size_t len, int line, int col) {
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 8; *parts = (Part *)realloc(*parts, sizeof(Part) * *cap); }
    (*parts)[*n].is_expr = is_expr;
    (*parts)[*n].text = wk_strndup(s, len);
    (*parts)[*n].len = len;
    (*parts)[*n].line = line;
    (*parts)[*n].col = col;
    (*n)++;
}

/* collect {expr} source with brace depth, skipping over string literals */
static void collect_expr(Lexer *L, size_t *start, size_t *end, int line, int col) {
    int depth = 1;
    *start = L->pos;
    while (L->pos < L->len) {
        int c = cur(L);
        if (c == '\\' && peekc(L, 1) == '"') {
            /* escaped quotes inside an interpolation: {m[\"key\"]} */
            adv(L); adv(L);
            while (L->pos < L->len && !(cur(L) == '\\' && peekc(L, 1) == '"') && cur(L) != '"') adv(L);
            if (cur(L) == '\\') { adv(L); adv(L); }
            continue;
        }
        if (c == '"' ) {
            adv(L);
            while (L->pos < L->len && cur(L) != '"') { if (cur(L) == '\\') adv(L); if (L->pos < L->len) adv(L); }
            if (L->pos < L->len) adv(L);
            continue;
        }
        if (c == '{') depth++;
        else if (c == '}') { if (--depth == 0) break; }
        adv(L);
    }
    if (L->pos >= L->len) lex_fail(L, line, col, "unterminated interpolation in string");
    *end = L->pos;
    adv(L); /* } */
}

static void lex_fstring(Lexer *L, int line, int col, size_t pos) {
    SB b;
    Part *parts = NULL;
    int n = 0, cap = 0;
    Token *t;
    sb_init(&b);
    adv(L); adv(L); /* f" */
    while (L->pos < L->len && cur(L) != '"') {
        if (cur(L) == '{' && peekc(L, 1) == '{') { adv(L); adv(L); sb_putc(&b, '{'); continue; }
        if (cur(L) == '}' && peekc(L, 1) == '}') { adv(L); adv(L); sb_putc(&b, '}'); continue; }
        if (cur(L) == '{') {
            size_t s, e;
            int el, ec;
            if (b.len) { add_part(&parts, &n, &cap, 0, b.buf, b.len, line, col); b.len = 0; }
            adv(L);
            el = L->line; ec = L->col;
            collect_expr(L, &s, &e, line, col);
            {
                SB ex;
                size_t k;
                sb_init(&ex);
                for (k = s; k < e; k++) {
                    if (L->src[k] == '\\' && k + 1 < e && L->src[k + 1] == '"') { sb_putc(&ex, '"'); k++; }
                    else sb_putc(&ex, L->src[k]);
                }
                add_part(&parts, &n, &cap, 1, ex.buf ? ex.buf : "", ex.len, el, ec);
                sb_free(&ex);
            }
            continue;
        }
        lex_escape(L, &b);
    }
    if (cur(L) != '"') { sb_free(&b); lex_fail(L, line, col, "unterminated f-string"); }
    adv(L);
    if (b.len || n == 0) add_part(&parts, &n, &cap, 0, b.buf ? b.buf : "", b.len, line, col);
    sb_free(&b);
    t = push_tok(L, TK_FSTR, line, col, pos);
    t->parts = parts;
    t->nparts = n;
}

static void lex_template(Lexer *L, int kind, int line, int col, size_t pos) {
    SB b;
    Part *parts = NULL;
    int n = 0, cap = 0;
    Token *t;
    sb_init(&b);
    adv(L); /* ` */
    while (L->pos < L->len && cur(L) != '`') {
        if (cur(L) == '\\' && (peekc(L, 1) == '`' || peekc(L, 1) == '{' || peekc(L, 1) == '}')) {
            adv(L); sb_putc(&b, (char)adv(L)); continue;
        }
        if (cur(L) == '{') {
            size_t s, e;
            int el, ec;
            if (b.len) { add_part(&parts, &n, &cap, 0, b.buf, b.len, line, col); b.len = 0; }
            adv(L);
            el = L->line; ec = L->col;
            collect_expr(L, &s, &e, line, col);
            add_part(&parts, &n, &cap, 1, L->src + s, e - s, el, ec);
            continue;
        }
        sb_putc(&b, (char)adv(L));
    }
    if (cur(L) != '`') { sb_free(&b); lex_fail(L, line, col, "unterminated template literal"); }
    adv(L);
    if (b.len) add_part(&parts, &n, &cap, 0, b.buf, b.len, line, col);
    sb_free(&b);
    t = push_tok(L, kind, line, col, pos);
    t->parts = parts;
    t->nparts = n;
}

static void lex_number(Lexer *L, int line, int col, size_t pos) {
    size_t start = L->pos;
    int is_float = 0, base = 10;
    char buf[128];
    size_t bl = 0;
    Token *t;
    if (cur(L) == '0' && (peekc(L, 1) == 'x' || peekc(L, 1) == 'X')) base = 16;
    else if (cur(L) == '0' && (peekc(L, 1) == 'b' || peekc(L, 1) == 'B')) base = 2;
    else if (cur(L) == '0' && (peekc(L, 1) == 'o' || peekc(L, 1) == 'O')) base = 8;
    if (base != 10) {
        uint64_t v = 0;
        int any = 0;
        adv(L); adv(L);
        while (1) {
            int c = cur(L), d;
            if (c == '_') { adv(L); continue; }
            d = hexval(c);
            if (d < 0 || d >= base) break;
            if (v > (UINT64_MAX - (uint64_t)d) / (uint64_t)base) lex_fail(L, line, col, "integer literal too large");
            v = v * (uint64_t)base + (uint64_t)d;
            any = 1;
            adv(L);
        }
        if (!any) lex_fail(L, line, col, "invalid number literal");
        t = push_tok(L, TK_INT, line, col, pos);
        t->i = (int64_t)v;
        t->end = L->pos;
        return;
    }
    while (isdigit(cur(L)) || cur(L) == '_') adv(L);
    if (cur(L) == '.' && isdigit(peekc(L, 1))) {
        is_float = 1;
        adv(L);
        while (isdigit(cur(L)) || cur(L) == '_') adv(L);
    }
    if ((cur(L) == 'e' || cur(L) == 'E') &&
        (isdigit(peekc(L, 1)) || ((peekc(L, 1) == '+' || peekc(L, 1) == '-') && isdigit(peekc(L, 2))))) {
        is_float = 1;
        adv(L);
        if (cur(L) == '+' || cur(L) == '-') adv(L);
        while (isdigit(cur(L))) adv(L);
    }
    for (; start < L->pos && bl < sizeof buf - 1; start++) if (L->src[start] != '_') buf[bl++] = L->src[start];
    buf[bl] = 0;
    if (is_float) {
        t = push_tok(L, TK_FLOAT, line, col, pos);
        t->f = strtod(buf, NULL);
    } else {
        char *e;
        long long v;
        errno = 0;
        v = strtoll(buf, &e, 10);
        if (errno == ERANGE) lex_fail(L, line, col, "integer literal %s is too large (integers are 64-bit)", buf);
        t = push_tok(L, TK_INT, line, col, pos);
        t->i = (int64_t)v;
    }
    t->end = L->pos;
}

/* raw text block for pyblock { ... } */
static void lex_rawblock(Lexer *L) {
    int line, col, depth = 1;
    size_t start;
    Token *t;
    skip_ws(L);
    if (cur(L) != '{') return;
    line = L->line; col = L->col;
    adv(L);
    start = L->pos;
    while (L->pos < L->len) {
        int c = cur(L);
        if (c == '"' || c == '\'') {
            int q = c;
            if (peekc(L, 1) == q && peekc(L, 2) == q) {
                adv(L); adv(L); adv(L);
                while (L->pos < L->len && !(cur(L) == q && peekc(L, 1) == q && peekc(L, 2) == q)) adv(L);
                if (L->pos < L->len) { adv(L); adv(L); adv(L); }
            } else {
                adv(L);
                while (L->pos < L->len && cur(L) != q && cur(L) != '\n') { if (cur(L) == '\\') adv(L); if (L->pos < L->len) adv(L); }
                if (L->pos < L->len && cur(L) == q) adv(L);
            }
            continue;
        }
        if (c == '#') { while (L->pos < L->len && cur(L) != '\n') adv(L); continue; }
        if (c == '{') depth++;
        else if (c == '}') { if (--depth == 0) break; }
        adv(L);
    }
    if (L->pos >= L->len) lex_fail(L, line, col, "unterminated pyblock");
    t = push_tok(L, TK_RAWBLOCK, line, col, start);
    t->s = wk_strndup(L->src + start, L->pos - start);
    t->slen = L->pos - start;
    adv(L);
}

#define T2(ch, k2, k1) if (cur(L) == ch) { adv(L); kind = k2; } else kind = k1
static void lex_symbol(Lexer *L, int line, int col, size_t pos) {
    int c = adv(L), kind = 0;
    switch (c) {
    case '+': T2('=', TK_PLUSEQ, TK_PLUS); break;
    case '-':
        if (cur(L) == '>') { adv(L); kind = TK_ARROW; }
        else { T2('=', TK_MINUSEQ, TK_MINUS); }
        break;
    case '*':
        if (cur(L) == '*') { adv(L); T2('=', TK_STARSTAREQ, TK_STARSTAR); }
        else { T2('=', TK_STAREQ, TK_STAR); }
        break;
    case '/': T2('=', TK_SLASHEQ, TK_SLASH); break;
    case '%': T2('=', TK_PERCENTEQ, TK_PERCENT); break;
    case '&':
        if (cur(L) == '&') { adv(L); kind = TK_AMPAMP; }
        else { T2('=', TK_AMPEQ, TK_AMP); }
        break;
    case '|':
        if (cur(L) == '|') { adv(L); kind = TK_PIPEPIPE; }
        else if (cur(L) == '>') { adv(L); kind = TK_PIPEGT; }
        else { T2('=', TK_PIPEEQ, TK_PIPE); }
        break;
    case '^': T2('=', TK_CARETEQ, TK_CARET); break;
    case '~': kind = TK_TILDE; break;
    case '<':
        if (cur(L) == '<') { adv(L); T2('=', TK_LSHIFTEQ, TK_LSHIFT); }
        else if (cur(L) == '-') { adv(L); kind = TK_CHANOP; }
        else { T2('=', TK_LTEQ, TK_LT); }
        break;
    case '>':
        if (cur(L) == '>') { adv(L); T2('=', TK_RSHIFTEQ, TK_RSHIFT); }
        else { T2('=', TK_GTEQ, TK_GT); }
        break;
    case '=':
        if (cur(L) == '=') { adv(L); kind = TK_EQEQ; }
        else { T2('>', TK_FATARROW, TK_EQ); }
        break;
    case '!': T2('=', TK_BANGEQ, TK_BANG); break;
    case '?':
        if (cur(L) == '.') { adv(L); kind = TK_QDOT; }
        else { T2('?', TK_QQ, TK_QUESTION); }
        break;
    case ':': T2(':', TK_DCOLON, TK_COLON); break;
    case ';': kind = TK_SEMI; break;
    case ',': kind = TK_COMMA; break;
    case '.':
        if (cur(L) == '.') { adv(L); T2('=', TK_DOTDOTEQ, TK_DOTDOT); }
        else kind = TK_DOT;
        break;
    case '(': kind = TK_LPAREN; break;
    case ')': kind = TK_RPAREN; break;
    case '{': kind = TK_LBRACE; break;
    case '}': kind = TK_RBRACE; break;
    case '[': kind = TK_LBRACKET; break;
    case ']': kind = TK_RBRACKET; break;
    case '#': kind = TK_HASH; break;
    default:
        if (c >= 32 && c < 127) lex_fail(L, line, col, "unexpected character '%c'", c);
        lex_fail(L, line, col, "unexpected character (byte 0x%02x)", c);
    }
    push_tok(L, kind, line, col, pos)->end = L->pos;
}

static void lex_all(Lexer *L) {
    for (;;) {
        int c, line, col;
        size_t pos;
        skip_ws(L);
        if (L->pos >= L->len) break;
        c = cur(L); line = L->line; col = L->col; pos = L->pos;
        if (isdigit(c) || (c == '.' && isdigit(peekc(L, 1)) && !(L->ntoks && (L->toks[L->ntoks - 1].kind == TK_DOT)))) {
            lex_number(L, line, col, pos);
            continue;
        }
        if (c == '"') { lex_string(L, line, col, pos, 0); L->toks[L->ntoks - 1].end = L->pos; continue; }
        if (c == 'f' && peekc(L, 1) == '"') { lex_fstring(L, line, col, pos); L->toks[L->ntoks - 1].end = L->pos; continue; }
        if (c == 'r' && peekc(L, 1) == '"') { adv(L); lex_string(L, line, col, pos, 1); L->toks[L->ntoks - 1].end = L->pos; continue; }
        if (c == 'b' && peekc(L, 1) == '"') { adv(L); lex_string(L, line, col, pos, 0); L->toks[L->ntoks - 1].end = L->pos; continue; }
        if (c == '$' && peekc(L, 1) == '`') { adv(L); lex_template(L, TK_SHELL, line, col, pos); L->toks[L->ntoks - 1].end = L->pos; continue; }
        if (c == '@') {
            size_t s;
            Token *t;
            adv(L);
            s = L->pos;
            while (is_id_char(cur(L))) adv(L);
            if (L->pos - s == 3 && !memcmp(L->src + s, "sql", 3) && cur(L) == '`') {
                lex_template(L, TK_SQL, line, col, pos);
                L->toks[L->ntoks - 1].end = L->pos;
                continue;
            }
            if (L->pos == s) lex_fail(L, line, col, "expected decorator name after '@'");
            t = push_tok(L, TK_AT, line, col, pos);
            t->sym = sym_intern(L->src + s, L->pos - s);
            t->end = L->pos;
            continue;
        }
        if (is_id_start(c)) {
            size_t s = L->pos;
            Sym *sy;
            Token *t;
            while (is_id_char(cur(L))) adv(L);
            sy = sym_intern(L->src + s, L->pos - s);
            if (sy == sym_c("true") || sy == sym_c("false")) {
                t = push_tok(L, TK_BOOL, line, col, pos);
                t->i = sy == sym_c("true");
            } else if (sy == sym_c("none")) {
                t = push_tok(L, TK_NONE, line, col, pos);
            } else if (is_keyword(sy)) {
                t = push_tok(L, TK_KEYWORD, line, col, pos);
            } else {
                t = push_tok(L, TK_IDENT, line, col, pos);
            }
            t->sym = sy;
            t->end = L->pos;
            if (sy == K_pyblock) lex_rawblock(L);
            continue;
        }
        lex_symbol(L, line, col, pos);
    }
    push_tok(L, TK_EOF, L->line, L->col, L->pos)->end = L->pos;
}

/* ═══════════════════════════ parser ═══════════════════════════════════ */
typedef struct Parser {
    Token *toks; int n, pos;
    const char *file;
    const char *src; size_t srclen;
    Diag *err;
    jmp_buf *jb;
    int no_struct;     /* disallow struct literals (if/while/for/match heads) */
    int pending_gt;    /* split >> in generics */
    int line_off, col_off;
} Parser;

static Node *parse_expr(Parser *P);
static Node *parse_stmt(Parser *P);
static Node *parse_block(Parser *P);
static Node *parse_pattern(Parser *P);
static TypeAnn *parse_type(Parser *P);
static Node *parse_primary(Parser *P);
static Node *parse_pipe(Parser *P);
static Node *parse_or(Parser *P);
static Node *parse_unary(Parser *P);

static PLAT_NORETURN void pfail(Parser *P, Token *t, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (P->err) {
        P->err->severity = "error";
        P->err->code = "syntax";
        P->err->message = wk_strdup(buf);
        P->err->file = P->file;
        P->err->line = t->line;
        P->err->col = t->col;
    }
    longjmp(*P->jb, 1);
}

static Token *C(Parser *P) { return &P->toks[P->pos]; }
static Token *PK(Parser *P, int o) { int i = P->pos + o; return &P->toks[i < P->n ? i : P->n - 1]; }
static Token *ADV(Parser *P) { Token *t = &P->toks[P->pos]; if (P->pos < P->n - 1) P->pos++; return t; }
static int CHK(Parser *P, int k) { return C(P)->kind == k; }
static int KWD(Parser *P, Sym *s) { return C(P)->kind == TK_KEYWORD && C(P)->sym == s; }
static Token *MATCH(Parser *P, int k) { return CHK(P, k) ? ADV(P) : NULL; }
static int MATCHKW(Parser *P, Sym *s) { if (KWD(P, s)) { ADV(P); return 1; } return 0; }
static int prev_line(Parser *P) { return P->pos > 0 ? P->toks[P->pos - 1].line : 1; }

static const char *tok_desc(Token *t) {
    static PLAT_TLS char buf[96];
    switch (t->kind) {
    case TK_EOF: return "end of file";
    case TK_INT: snprintf(buf, sizeof buf, "number %lld", (long long)t->i); return buf;
    case TK_FLOAT: return "number";
    case TK_STR: return "string literal";
    case TK_FSTR: return "f-string";
    case TK_IDENT: snprintf(buf, sizeof buf, "identifier '%s'", t->sym->name); return buf;
    case TK_KEYWORD: snprintf(buf, sizeof buf, "keyword '%s'", t->sym->name); return buf;
    case TK_BOOL: return t->i ? "'true'" : "'false'";
    case TK_NONE: return "'none'";
    default: snprintf(buf, sizeof buf, "'%s'", tok_op_str(t->kind)); return buf;
    }
}

static Token *EXPECT(Parser *P, int k, const char *what) {
    if (CHK(P, k)) return ADV(P);
    if (P->pending_gt && k == TK_GT) { P->pending_gt--; return C(P); }
    pfail(P, C(P), "expected %s, found %s", what, tok_desc(C(P)));
}

static Sym *EXPECT_IDENT(Parser *P, const char *what) {
    Token *t = C(P);
    if (t->kind == TK_IDENT) { ADV(P); return t->sym; }
    pfail(P, t, "expected %s, found %s", what, tok_desc(t));
}

static void skip_semis(Parser *P) { while (MATCH(P, TK_SEMI)) {} }

Node *node_new(int kind, int line, int col) {
    Node *n = (Node *)calloc(1, sizeof(Node));
    n->kind = (uint16_t)kind;
    n->line = line;
    n->col = col;
    n->eline = line;
    return n;
}
static Node *NN(Parser *P, int kind, Token *t) {
    Node *n = node_new(kind, t->line + P->line_off, t->col + (t->line == 1 ? P->col_off : 0));
    n->file = P->file;
    return n;
}
void nl_push(NodeList *l, Node *n) {
    if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 4; l->items = (Node **)realloc(l->items, sizeof(Node *) * l->cap); }
    l->items[l->n++] = n;
}
static void sym_push(Sym ***arr, int *n, Sym *s) {
    *arr = (Sym **)realloc(*arr, sizeof(Sym *) * (*n + 1));
    (*arr)[(*n)++] = s;
}
static void finish(Parser *P, Node *n) { n->eline = prev_line(P) + P->line_off; }

static Value pin_str(const char *s, size_t n) {
    Value v = str_new(s, n);
    gc_pin(v.u.p);
    return v;
}

/* ── types ── */
static TypeAnn *type_new(Token *t) {
    TypeAnn *ty = (TypeAnn *)calloc(1, sizeof(TypeAnn));
    ty->line = t->line; ty->col = t->col;
    return ty;
}
static void type_push(TypeAnn *ty, TypeAnn *p) {
    ty->params = (TypeAnn **)realloc(ty->params, sizeof(TypeAnn *) * (ty->nparams + 1));
    ty->params[ty->nparams++] = p;
}
static void expect_gt(Parser *P) {
    if (P->pending_gt) { P->pending_gt--; return; }
    if (CHK(P, TK_GT)) { ADV(P); return; }
    if (CHK(P, TK_RSHIFT)) { ADV(P); P->pending_gt++; return; }
    if (CHK(P, TK_GTEQ)) pfail(P, C(P), "write '> =' with a space after a generic type");
    pfail(P, C(P), "expected '>' to close generic type, found %s", tok_desc(C(P)));
}
static int at_gt(Parser *P) { return P->pending_gt || CHK(P, TK_GT) || CHK(P, TK_RSHIFT); }

static TypeAnn *parse_type(Parser *P) {
    Token *t = C(P);
    TypeAnn *ty = type_new(t);
    if (MATCH(P, TK_QUESTION)) ty->nullable = 1;
    else if (MATCH(P, TK_STAR)) ty->pointer = 1;
    else if (MATCH(P, TK_AMP)) ty->ref = 1;
    if (CHK(P, TK_LBRACKET)) {
        ADV(P);
        if (CHK(P, TK_INT)) ty->array_size = ADV(P)->i;
        EXPECT(P, TK_RBRACKET, "']'");
        ty->array = 1;
    }
    if (KWD(P, K_fn)) {
        ADV(P);
        ty->name = sym_c("fn");
        if (!CHK(P, TK_LPAREN)) return ty;   /* bare `fn` type */
        EXPECT(P, TK_LPAREN, "'('");
        while (!CHK(P, TK_RPAREN) && !CHK(P, TK_EOF)) { type_push(ty, parse_type(P)); if (!MATCH(P, TK_COMMA)) break; }
        EXPECT(P, TK_RPAREN, "')'");
        if (MATCH(P, TK_ARROW)) type_push(ty, parse_type(P));
        return ty;
    }
    if (CHK(P, TK_LPAREN)) {   /* tuple type (A, B) */
        ADV(P);
        ty->name = sym_c("tuple");
        while (!CHK(P, TK_RPAREN) && !CHK(P, TK_EOF)) { type_push(ty, parse_type(P)); if (!MATCH(P, TK_COMMA)) break; }
        EXPECT(P, TK_RPAREN, "')'");
        return ty;
    }
    if (KWD(P, K_chan)) {
        ADV(P);
        ty->name = I_chan;
        if (MATCH(P, TK_LT)) { type_push(ty, parse_type(P)); expect_gt(P); }
        return ty;
    }
    if (C(P)->kind == TK_NONE) { ADV(P); ty->name = sym_c("none"); return ty; }
    if (C(P)->kind == TK_KEYWORD && (C(P)->sym == K_self)) { ADV(P); ty->name = sym_c("Self"); return ty; }
    ty->name = EXPECT_IDENT(P, "a type name");
    while (CHK(P, TK_DOT) && PK(P, 1)->kind == TK_IDENT) { ADV(P); ty->name = ADV(P)->sym; }
    if (MATCH(P, TK_LT)) {
        while (!at_gt(P) && !CHK(P, TK_EOF)) { type_push(ty, parse_type(P)); if (P->pending_gt || !MATCH(P, TK_COMMA)) break; }
        expect_gt(P);
    }
    return ty;
}

static void parse_type_params(Parser *P, Node *n) {
    if (!MATCH(P, TK_LT)) return;
    while (!at_gt(P) && !CHK(P, TK_EOF)) {
        sym_push(&n->syms, &n->nsyms, EXPECT_IDENT(P, "a type parameter"));
        if (MATCH(P, TK_COLON)) {
            parse_type(P);
            while (MATCH(P, TK_PLUS)) parse_type(P);
        }
        if (!MATCH(P, TK_COMMA)) break;
    }
    expect_gt(P);
}

/* ── program / statements ── */
static void parse_decorators(Parser *P, Sym ***decos, int *n) {
    while (CHK(P, TK_AT)) {
        Token *t = ADV(P);
        sym_push(decos, n, t->sym);
        if (CHK(P, TK_LPAREN)) {   /* decorator args are accepted and ignored */
            int depth = 0;
            do {
                if (CHK(P, TK_LPAREN)) depth++;
                else if (CHK(P, TK_RPAREN)) depth--;
                ADV(P);
            } while (depth > 0 && !CHK(P, TK_EOF));
        }
        skip_semis(P);
    }
}

static Node *parse_fn(Parser *P, Sym **decos, int ndecos, int is_async);
static Node *parse_class(Parser *P, Sym **decos, int ndecos);
static Node *parse_actor(Parser *P);
static Node *parse_struct(Parser *P);
static Node *parse_impl(Parser *P);
static Node *parse_interface(Parser *P);
static Node *parse_enum(Parser *P);
static Node *parse_import(Parser *P);
static Node *parse_module(Parser *P);
static Node *parse_macro(Parser *P);
static Node *parse_let(Parser *P, int mutable_);
static Node *parse_const(Parser *P);

static Node *parse_decl_after_decorators(Parser *P, Sym **decos, int nd) {
    Token *t = C(P);
    if (t->kind == TK_KEYWORD) {
        if (t->sym == K_fn) return parse_fn(P, decos, nd, 0);
        if (t->sym == K_async) { ADV(P); return parse_fn(P, decos, nd, 1); }
        if (t->sym == K_class || t->sym == K_abstract) return parse_class(P, decos, nd);
        if (t->sym == K_actor) return parse_actor(P);
        if (t->sym == K_struct) return parse_struct(P);
        if (t->sym == K_pub) { ADV(P); return parse_decl_after_decorators(P, decos, nd); }
    }
    pfail(P, t, "expected fn or class after decorator, found %s", tok_desc(t));
}

static int is_assign_tok(int k) {
    return k == TK_EQ || k == TK_PLUSEQ || k == TK_MINUSEQ || k == TK_STAREQ || k == TK_SLASHEQ ||
           k == TK_PERCENTEQ || k == TK_STARSTAREQ || k == TK_AMPEQ || k == TK_PIPEEQ || k == TK_CARETEQ ||
           k == TK_LSHIFTEQ || k == TK_RSHIFTEQ;
}

static Node *parse_stmt(Parser *P) {
    Token *t = C(P);
    Node *e;
    if (t->kind == TK_AT) {
        Sym **decos = NULL;
        int nd = 0;
        parse_decorators(P, &decos, &nd);
        return parse_decl_after_decorators(P, decos, nd);
    }
    if (t->kind == TK_KEYWORD) {
        Sym *k = t->sym;
        if (k == K_let) return parse_let(P, 0);
        if (k == K_var) return parse_let(P, 1);
        if (k == K_const) return parse_const(P);
        if (k == K_fn && PK(P, 1)->kind != TK_LPAREN) return parse_fn(P, NULL, 0, 0);
        if (k == K_async) { ADV(P); return parse_fn(P, NULL, 0, 1); }
        if (k == K_class || k == K_abstract) return parse_class(P, NULL, 0);
        if (k == K_struct) return parse_struct(P);
        if (k == K_impl) return parse_impl(P);
        if (k == K_interface) return parse_interface(P);
        if (k == K_enum) return parse_enum(P);
        if (k == K_actor) return parse_actor(P);
        if (k == K_import) return parse_import(P);
        if (k == K_module) return parse_module(P);
        if (k == K_macro) return parse_macro(P);
        if (k == K_pub || k == K_priv || k == K_static) { ADV(P); return parse_stmt(P); }
        if (k == K_if) {
            Node *n = NN(P, N_IF, t);
            ADV(P);
            P->no_struct++;
            n->a = parse_expr(P);
            P->no_struct--;
            n->b = parse_block(P);
            while (MATCHKW(P, K_else)) {
                if (KWD(P, K_if)) {
                    Node *ei;
                    Token *it = ADV(P);
                    ei = NN(P, N_IF, it);
                    P->no_struct++;
                    ei->a = parse_expr(P);
                    P->no_struct--;
                    ei->b = parse_block(P);
                    nl_push(&n->l1, ei);
                } else {
                    n->c = parse_block(P);
                    break;
                }
            }
            finish(P, n);
            return n;
        }
        if (k == K_while) {
            Node *n = NN(P, N_WHILE, t);
            ADV(P);
            P->no_struct++;
            n->a = parse_expr(P);
            P->no_struct--;
            n->b = parse_block(P);
            finish(P, n);
            return n;
        }
        if (k == K_do) {
            Node *n = NN(P, N_DOWHILE, t);
            ADV(P);
            n->b = parse_block(P);
            if (!MATCHKW(P, K_while)) pfail(P, C(P), "expected 'while' after do-block");
            n->a = parse_expr(P);
            MATCH(P, TK_SEMI);
            finish(P, n);
            return n;
        }
        if (k == K_for) {
            Node *n;
            ADV(P);
            if (CHK(P, TK_LPAREN) && !(PK(P, 1)->kind == TK_IDENT && (PK(P, 2)->kind == TK_COMMA || PK(P, 2)->kind == TK_RPAREN))) {
                n = NN(P, N_FORC, t);
                ADV(P);
                if (!CHK(P, TK_SEMI)) {
                    if (KWD(P, K_let) || KWD(P, K_var)) n->a = parse_let(P, 1);
                    else n->a = parse_stmt(P);
                } else ADV(P);
                if (n->a && P->toks[P->pos - 1].kind != TK_SEMI) EXPECT(P, TK_SEMI, "';'");
                if (!CHK(P, TK_SEMI)) n->b = parse_expr(P);
                EXPECT(P, TK_SEMI, "';'");
                if (!CHK(P, TK_RPAREN)) {
                    Node *se = parse_expr(P);
                    if (is_assign_tok(C(P)->kind)) {
                        Node *as = node_new(N_ASSIGN, se->line, se->col);
                        as->op = (uint16_t)ADV(P)->kind;
                        as->a = se;
                        as->b = parse_expr(P);
                        se = as;
                    }
                    n->c = se;
                }
                EXPECT(P, TK_RPAREN, "')'");
                n->d = parse_block(P);
                finish(P, n);
                return n;
            }
            n = NN(P, N_FORIN, t);
            {
                int paren = MATCH(P, TK_LPAREN) != NULL;
                do {
                    Token *vt = C(P);
                    if (vt->kind == TK_IDENT) { ADV(P); sym_push(&n->syms, &n->nsyms, vt->sym); }
                    else pfail(P, vt, "expected loop variable name, found %s", tok_desc(vt));
                } while (MATCH(P, TK_COMMA));
                if (paren) EXPECT(P, TK_RPAREN, "')'");
            }
            if (!MATCHKW(P, K_in)) pfail(P, C(P), "expected 'in' in for loop, found %s", tok_desc(C(P)));
            P->no_struct++;
            n->a = parse_expr(P);
            P->no_struct--;
            n->b = parse_block(P);
            n->name = n->syms[0];
            finish(P, n);
            return n;
        }
        if (k == K_return) {
            Node *n = NN(P, N_RETURN, t);
            ADV(P);
            if (!CHK(P, TK_SEMI) && !CHK(P, TK_RBRACE) && !CHK(P, TK_EOF) && C(P)->line == t->line) {
                n->a = parse_expr(P);
                if (CHK(P, TK_COMMA)) {
                    Node *tup = NN(P, N_TUPLE, t);
                    nl_push(&tup->l1, n->a);
                    while (MATCH(P, TK_COMMA)) nl_push(&tup->l1, parse_expr(P));
                    n->a = tup;
                }
            }
            MATCH(P, TK_SEMI);
            finish(P, n);
            return n;
        }
        if (k == K_break || k == K_continue) {
            Node *n = NN(P, k == K_break ? N_BREAK : N_CONTINUE, t);
            ADV(P);
            if (CHK(P, TK_IDENT) && C(P)->line == t->line) n->name = ADV(P)->sym;
            MATCH(P, TK_SEMI);
            return n;
        }
        if (k == K_defer || k == K_go) {
            Node *n = NN(P, k == K_defer ? N_DEFER : N_GO, t);
            ADV(P);
            if (CHK(P, TK_LBRACE)) n->a = parse_block(P);
            else n->a = parse_expr(P);
            MATCH(P, TK_SEMI);
            finish(P, n);
            return n;
        }
        if (k == K_unsafe) {
            Node *n = NN(P, N_UNSAFE, t);
            ADV(P);
            n->a = parse_block(P);
            finish(P, n);
            return n;
        }
        if (k == K_pyblock) {
            Node *n = NN(P, N_PYBLOCK, t);
            ADV(P);
            if (!CHK(P, TK_RAWBLOCK)) pfail(P, C(P), "expected '{' after pyblock");
            n->str = wk_strdup(C(P)->s);
            n->slen = C(P)->slen;
            ADV(P);
            finish(P, n);
            return n;
        }
        if (k == K_receive) {
            Node *n = NN(P, N_RECEIVE, t);
            ADV(P);
            if (CHK(P, TK_IDENT) && C(P)->sym == I_timeout) { ADV(P); n->a = parse_expr(P); }
            EXPECT(P, TK_LBRACE, "'{'");
            skip_semis(P);
            while (!CHK(P, TK_RBRACE) && !CHK(P, TK_EOF)) {
                Node *arm = NN(P, N_ARM, C(P));
                arm->a = parse_pattern(P);
                if (MATCHKW(P, K_if)) arm->b = parse_expr(P);
                EXPECT(P, TK_FATARROW, "'=>'");
                arm->c = CHK(P, TK_LBRACE) ? parse_block(P) : parse_expr(P);
                nl_push(&n->l1, arm);
                MATCH(P, TK_COMMA);
                skip_semis(P);
            }
            EXPECT(P, TK_RBRACE, "'}'");
            finish(P, n);
            return n;
        }
        if (k == K_comptime) {
            Node *n = NN(P, N_EXPR, t), *ce = NN(P, N_COMPTIME, t);
            ADV(P);
            ce->a = parse_expr(P);
            n->a = ce;
            MATCH(P, TK_SEMI);
            finish(P, n);
            return n;
        }
    }
    /* labeled loop */
    if (t->kind == TK_IDENT && PK(P, 1)->kind == TK_COLON &&
        (PK(P, 2)->kind == TK_KEYWORD && (PK(P, 2)->sym == K_for || PK(P, 2)->sym == K_while || PK(P, 2)->sym == K_do))) {
        Sym *label = t->sym;
        Node *loop;
        ADV(P); ADV(P);
        skip_semis(P);
        loop = parse_stmt(P);
        loop->name = (loop->kind == N_FORIN) ? loop->name : loop->name;
        if (loop->kind == N_FORIN || loop->kind == N_WHILE || loop->kind == N_FORC || loop->kind == N_DOWHILE) {
            /* store label in l3 sentinel: use decos slot */
            sym_push(&loop->decos, &loop->ndecos, label);
        }
        return loop;
    }
    e = parse_expr(P);
    if (CHK(P, TK_COMMA)) {
        /* a, b = expr, expr */
        Node *tgt = node_new(N_TUPLE, e->line, e->col), *val;
        nl_push(&tgt->l1, e);
        while (MATCH(P, TK_COMMA)) nl_push(&tgt->l1, parse_expr(P));
        if (!CHK(P, TK_EQ)) pfail(P, C(P), "expected '=' after assignment targets");
        ADV(P);
        val = parse_expr(P);
        if (CHK(P, TK_COMMA)) {
            Node *tv = node_new(N_TUPLE, val->line, val->col);
            nl_push(&tv->l1, val);
            while (MATCH(P, TK_COMMA)) nl_push(&tv->l1, parse_expr(P));
            val = tv;
        }
        {
            Node *as = node_new(N_ASSIGN, e->line, e->col);
            as->file = P->file;
            as->op = TK_EQ;
            as->a = tgt;
            as->b = val;
            MATCH(P, TK_SEMI);
            finish(P, as);
            return as;
        }
    }
    if (is_assign_tok(C(P)->kind)) {
        Node *as = node_new(N_ASSIGN, e->line, e->col);
        as->file = P->file;
        as->op = (uint16_t)ADV(P)->kind;
        as->a = e;
        if (e->kind != N_IDENT && e->kind != N_MEMBER && e->kind != N_INDEX && e->kind != N_DEREF)
            pfail(P, &P->toks[P->pos - 1], "invalid assignment target (%s)", node_kind_name(e->kind));
        as->b = parse_expr(P);
        MATCH(P, TK_SEMI);
        finish(P, as);
        return as;
    }
    {
        Node *n = node_new(N_EXPR, e->line, e->col);
        n->file = P->file;
        n->a = e;
        MATCH(P, TK_SEMI);
        finish(P, n);
        return n;
    }
}

static Node *parse_block(Parser *P) {
    Token *t = C(P);
    Node *b = NN(P, N_BLOCK, t);
    int save = P->no_struct;
    EXPECT(P, TK_LBRACE, "'{'");
    P->no_struct = 0;
    skip_semis(P);
    while (!CHK(P, TK_RBRACE) && !CHK(P, TK_EOF)) {
        nl_push(&b->l1, parse_stmt(P));
        skip_semis(P);
    }
    EXPECT(P, TK_RBRACE, "'}' to close block");
    P->no_struct = save;
    finish(P, b);
    return b;
}

static Node *parse_let(Parser *P, int mutable_) {
    Token *t = ADV(P);
    Node *n = NN(P, N_LET, t);
    if (mutable_) n->flags |= NF_MUTABLE;
    if (CHK(P, TK_LPAREN)) {
        ADV(P);
        do { sym_push(&n->syms, &n->nsyms, EXPECT_IDENT(P, "a variable name")); } while (MATCH(P, TK_COMMA));
        EXPECT(P, TK_RPAREN, "')'");
    } else {
        sym_push(&n->syms, &n->nsyms, EXPECT_IDENT(P, "a variable name"));
        while (CHK(P, TK_COMMA) && PK(P, 1)->kind == TK_IDENT) {
            ADV(P);
            sym_push(&n->syms, &n->nsyms, ADV(P)->sym);
        }
    }
    n->name = n->syms[0];
    if (MATCH(P, TK_COLON)) n->type = parse_type(P);
    if (MATCH(P, TK_EQ)) n->a = parse_expr(P);
    MATCH(P, TK_SEMI);
    finish(P, n);
    return n;
}

static Node *parse_const(Parser *P) {
    Token *t = ADV(P);
    Node *n = NN(P, N_CONST, t);
    n->name = EXPECT_IDENT(P, "a constant name");
    sym_push(&n->syms, &n->nsyms, n->name);
    if (MATCH(P, TK_COLON)) n->type = parse_type(P);
    EXPECT(P, TK_EQ, "'=' (constants need a value)");
    n->a = parse_expr(P);
    MATCH(P, TK_SEMI);
    finish(P, n);
    return n;
}

static Node *parse_param(Parser *P) {
    Token *t = C(P);
    Node *n = NN(P, N_PARAM, t);
    if (MATCH(P, TK_DOTDOT) || MATCH(P, TK_DOTDOTEQ)) n->flags |= NF_VARIADIC;
    if (KWD(P, K_var) || KWD(P, K_let)) { if (C(P)->sym == K_var) n->flags |= NF_SELFMUT; ADV(P); }
    if (C(P)->kind == TK_KEYWORD && (C(P)->sym == K_self || C(P)->sym == K_super || C(P)->sym == K_new)) n->name = ADV(P)->sym;
    else if (CHK(P, TK_AMP) && PK(P, 1)->kind == TK_KEYWORD && PK(P, 1)->sym == K_self) { ADV(P); n->name = ADV(P)->sym; }
    else n->name = EXPECT_IDENT(P, "a parameter name");
    if (MATCH(P, TK_DOTDOT)) n->flags |= NF_VARIADIC;   /* name.. */
    if (MATCH(P, TK_COLON)) n->type = parse_type(P);
    if (MATCH(P, TK_EQ)) n->a = parse_expr(P);
    return n;
}

static void parse_params(Parser *P, Node *fn) {
    EXPECT(P, TK_LPAREN, "'(' to start parameter list");
    while (!CHK(P, TK_RPAREN) && !CHK(P, TK_EOF)) {
        nl_push(&fn->l1, parse_param(P));
        if (!MATCH(P, TK_COMMA)) break;
    }
    EXPECT(P, TK_RPAREN, "')' to close parameter list");
}

static Node *parse_fn(Parser *P, Sym **decos, int ndecos, int is_async) {
    Token *t = ADV(P);   /* fn */
    Node *n = NN(P, N_FN, t);
    Token *nt = C(P);
    n->decos = decos;
    n->ndecos = ndecos;
    if (is_async) n->flags |= NF_ASYNC;
    if (nt->kind == TK_KEYWORD && (nt->sym == K_new || nt->sym == K_self || nt->sym == K_super || nt->sym == K_static || nt->sym == K_some || nt->sym == K_ok || nt->sym == K_err))
        n->name = ADV(P)->sym;
    else if (nt->kind == TK_IDENT && nt->sym == I_operator) {
        Token *op;
        char buf[32];
        ADV(P);
        op = ADV(P);
        if (op->kind == TK_LBRACKET) { EXPECT(P, TK_RBRACKET, "']'"); snprintf(buf, sizeof buf, "operator[]"); }
        else if (op->kind == TK_LPAREN) { EXPECT(P, TK_RPAREN, "')'"); snprintf(buf, sizeof buf, "operator()"); }
        else snprintf(buf, sizeof buf, "operator%s", tok_op_str(op->kind));
        n->name = sym_c(buf);
    } else n->name = EXPECT_IDENT(P, "a function name");
    {
        Node tp;
        memset(&tp, 0, sizeof tp);
        parse_type_params(P, &tp);
        n->syms = tp.syms;
        n->nsyms = tp.nsyms;
    }
    parse_params(P, n);
    if (MATCH(P, TK_ARROW)) n->type = parse_type(P);
    if (CHK(P, TK_LBRACE)) { n->a = parse_block(P); n->flags |= NF_HASBODY; }
    else if (CHK(P, TK_FATARROW)) {   /* fn f(x) => expr; */
        Node *b, *r;
        Token *at = ADV(P);
        b = NN(P, N_BLOCK, at);
        r = NN(P, N_RETURN, at);
        r->a = parse_expr(P);
        nl_push(&b->l1, r);
        n->a = b;
        n->flags |= NF_HASBODY;
        MATCH(P, TK_SEMI);
    } else MATCH(P, TK_SEMI);
    finish(P, n);
    return n;
}

static Node *parse_field(Parser *P, Token *t) {
    Node *f = NN(P, N_FIELD, t);
    f->name = EXPECT_IDENT(P, "a field name");
    if (MATCH(P, TK_COLON)) f->type = parse_type(P);
    if (MATCH(P, TK_EQ)) f->a = parse_expr(P);
    return f;
}

static void parse_class_body(Parser *P, Node *n) {
    EXPECT(P, TK_LBRACE, "'{' to start class body");
    skip_semis(P);
    while (!CHK(P, TK_RBRACE) && !CHK(P, TK_EOF)) {
        Sym **decos = NULL;
        int nd = 0, is_abs = 0, is_over = 0, is_async = 0, is_static = 0;
        parse_decorators(P, &decos, &nd);
        for (;;) {
            if (KWD(P, K_abstract)) { is_abs = 1; ADV(P); }
            else if (KWD(P, K_override)) { is_over = 1; ADV(P); }
            else if (KWD(P, K_async)) { is_async = 1; ADV(P); }
            else if (KWD(P, K_pub) || KWD(P, K_priv)) ADV(P);
            else if (KWD(P, K_static)) { is_static = 1; ADV(P); }
            else break;
        }
        if (KWD(P, K_fn)) {
            Node *fn = parse_fn(P, decos, nd, is_async);
            if (is_abs) fn->flags |= NF_ABSTRACT;
            if (is_over) fn->flags |= NF_OVERRIDE;
            if (is_static) fn->flags |= NF_STATIC;
            nl_push(&n->l2, fn);
        } else if (KWD(P, K_let) || KWD(P, K_var) || KWD(P, K_const)) {
            Token *t = ADV(P);
            Node *f = parse_field(P, t);
            if (t->sym == K_var) f->flags |= NF_MUTABLE;
            if (is_static || t->sym == K_const) f->flags |= NF_STATIC;
            nl_push(&n->l1, f);
            MATCH(P, TK_SEMI); MATCH(P, TK_COMMA);
        } else if (CHK(P, TK_IDENT) && PK(P, 1)->kind == TK_COLON) {
            Node *f = parse_field(P, C(P));
            f->flags |= NF_MUTABLE;
            nl_push(&n->l1, f);
            MATCH(P, TK_SEMI); MATCH(P, TK_COMMA);
        } else {
            pfail(P, C(P), "expected a field (var name: Type) or method (fn) in %s body, found %s",
                  n->kind == N_ACTOR ? "actor" : "class", tok_desc(C(P)));
        }
        skip_semis(P);
    }
    EXPECT(P, TK_RBRACE, "'}' to close class body");
}

static Node *parse_class(Parser *P, Sym **decos, int ndecos) {
    Token *t = C(P);
    Node *n = NN(P, N_CLASS, t);
    if (KWD(P, K_abstract)) { n->flags |= NF_ABSTRACT; ADV(P); }
    if (!MATCHKW(P, K_class)) pfail(P, C(P), "expected 'class'");
    n->decos = decos; n->ndecos = ndecos;
    n->name = EXPECT_IDENT(P, "a class name");
    {
        Node tp;
        memset(&tp, 0, sizeof tp);
        parse_type_params(P, &tp);
        n->syms = tp.syms; n->nsyms = tp.nsyms;
    }
    if (MATCHKW(P, K_extends)) {
        n->str = wk_strdup(EXPECT_IDENT(P, "a parent class name")->name);
        if (MATCH(P, TK_LT)) { while (!at_gt(P) && !CHK(P, TK_EOF)) { parse_type(P); if (!MATCH(P, TK_COMMA)) break; } expect_gt(P); }
    }
    if (CHK(P, TK_IDENT) && C(P)->sym == I_implements) {
        ADV(P);
        do {
            Node *ifc = NN(P, N_IDENT, C(P));
            ifc->name = EXPECT_IDENT(P, "an interface name");
            nl_push(&n->l3, ifc);
        } while (MATCH(P, TK_COMMA));
    }
    parse_class_body(P, n);
    finish(P, n);
    return n;
}

static Node *parse_actor(Parser *P) {
    Token *t = ADV(P);
    Node *n = NN(P, N_ACTOR, t);
    n->name = EXPECT_IDENT(P, "an actor name");
    {
        Node tp;
        memset(&tp, 0, sizeof tp);
        parse_type_params(P, &tp);
        n->syms = tp.syms; n->nsyms = tp.nsyms;
    }
    if (MATCHKW(P, K_extends)) n->str = wk_strdup(EXPECT_IDENT(P, "a parent name")->name);
    parse_class_body(P, n);
    finish(P, n);
    return n;
}

static Node *parse_struct(Parser *P) {
    Token *t = ADV(P);
    Node *n = NN(P, N_STRUCT, t);
    n->name = EXPECT_IDENT(P, "a struct name");
    {
        Node tp;
        memset(&tp, 0, sizeof tp);
        parse_type_params(P, &tp);
        n->syms = tp.syms; n->nsyms = tp.nsyms;
    }
    EXPECT(P, TK_LBRACE, "'{' to start struct body");
    skip_semis(P);
    while (!CHK(P, TK_RBRACE) && !CHK(P, TK_EOF)) {
        if (KWD(P, K_pub) || KWD(P, K_var) || KWD(P, K_let)) { ADV(P); continue; }
        if (KWD(P, K_fn)) { nl_push(&n->l2, parse_fn(P, NULL, 0, 0)); skip_semis(P); continue; }
        nl_push(&n->l1, parse_field(P, C(P)));
        if (!MATCH(P, TK_COMMA)) MATCH(P, TK_SEMI);
        skip_semis(P);
    }
    EXPECT(P, TK_RBRACE, "'}' to close struct");
    finish(P, n);
    return n;
}

static Node *parse_impl(Parser *P) {
    Token *t = ADV(P);
    Node *n = NN(P, N_IMPL, t);
    Sym *first = EXPECT_IDENT(P, "a type name");
    if (MATCH(P, TK_LT)) { while (!at_gt(P) && !CHK(P, TK_EOF)) { parse_type(P); if (!MATCH(P, TK_COMMA)) break; } expect_gt(P); }
    n->name = first;
    if (MATCHKW(P, K_for)) {
        n->str = wk_strdup(first->name);   /* interface */
        n->name = EXPECT_IDENT(P, "a type name");
        if (MATCH(P, TK_LT)) { while (!at_gt(P) && !CHK(P, TK_EOF)) { parse_type(P); if (!MATCH(P, TK_COMMA)) break; } expect_gt(P); }
    }
    EXPECT(P, TK_LBRACE, "'{'");
    skip_semis(P);
    while (!CHK(P, TK_RBRACE) && !CHK(P, TK_EOF)) {
        Sym **decos = NULL;
        int nd = 0, is_async = 0;
        parse_decorators(P, &decos, &nd);
        while (KWD(P, K_pub) || KWD(P, K_override) || KWD(P, K_static)) ADV(P);
        if (MATCHKW(P, K_async)) is_async = 1;
        if (!KWD(P, K_fn)) pfail(P, C(P), "expected 'fn' in impl block, found %s", tok_desc(C(P)));
        nl_push(&n->l2, parse_fn(P, decos, nd, is_async));
        skip_semis(P);
    }
    EXPECT(P, TK_RBRACE, "'}'");
    finish(P, n);
    return n;
}

static Node *parse_interface(Parser *P) {
    Token *t = ADV(P);
    Node *n = NN(P, N_INTERFACE, t);
    n->name = EXPECT_IDENT(P, "an interface name");
    {
        Node tp;
        memset(&tp, 0, sizeof tp);
        parse_type_params(P, &tp);
        n->syms = tp.syms; n->nsyms = tp.nsyms;
    }
    if (MATCHKW(P, K_extends)) {
        do {
            Node *e = NN(P, N_IDENT, C(P));
            e->name = EXPECT_IDENT(P, "an interface name");
            nl_push(&n->l3, e);
        } while (MATCH(P, TK_COMMA));
    }
    EXPECT(P, TK_LBRACE, "'{'");
    skip_semis(P);
    while (!CHK(P, TK_RBRACE) && !CHK(P, TK_EOF)) {
        Token *mt;
        Node *m;
        while (KWD(P, K_pub) || KWD(P, K_async)) ADV(P);
        mt = C(P);
        if (KWD(P, K_fn)) m = parse_fn(P, NULL, 0, 0);
        else {
            m = NN(P, N_FN, mt);
            m->name = EXPECT_IDENT(P, "a method name");
            parse_params(P, m);
            if (MATCH(P, TK_ARROW)) m->type = parse_type(P);
            if (CHK(P, TK_LBRACE)) { m->a = parse_block(P); m->flags |= NF_HASBODY; }
            else MATCH(P, TK_SEMI);
        }
        nl_push(&n->l2, m);
        skip_semis(P);
    }
    EXPECT(P, TK_RBRACE, "'}'");
    finish(P, n);
    return n;
}

static Node *parse_enum(Parser *P) {
    Token *t = ADV(P);
    Node *n = NN(P, N_ENUM, t);
    n->name = EXPECT_IDENT(P, "an enum name");
    {
        Node tp;
        memset(&tp, 0, sizeof tp);
        parse_type_params(P, &tp);
        n->syms = tp.syms; n->nsyms = tp.nsyms;
    }
    EXPECT(P, TK_LBRACE, "'{'");
    skip_semis(P);
    while (!CHK(P, TK_RBRACE) && !CHK(P, TK_EOF)) {
        Token *vt = C(P);
        Node *v;
        if (KWD(P, K_fn)) { nl_push(&n->l2, parse_fn(P, NULL, 0, 0)); skip_semis(P); continue; }
        v = NN(P, N_VARIANT, vt);
        v->name = EXPECT_IDENT(P, "a variant name");
        if (MATCH(P, TK_LPAREN)) {
            while (!CHK(P, TK_RPAREN) && !CHK(P, TK_EOF)) {
                TypeAnn *ty = parse_type(P);
                Node *f = node_new(N_FIELD, ty->line, ty->col);
                f->type = ty;
                nl_push(&v->l1, f);
                if (!MATCH(P, TK_COMMA)) break;
            }
            EXPECT(P, TK_RPAREN, "')'");
        } else if (CHK(P, TK_LBRACE)) {
            ADV(P);
            while (!CHK(P, TK_RBRACE) && !CHK(P, TK_EOF)) {
                Node *f = parse_field(P, C(P));
                nl_push(&v->l1, f);
                if (!MATCH(P, TK_COMMA)) break;
            }
            EXPECT(P, TK_RBRACE, "'}'");
            v->flags |= NF_PAREN;  /* struct-like variant */
        }
        if (MATCH(P, TK_EQ)) v->a = parse_expr(P);
        nl_push(&n->l1, v);
        MATCH(P, TK_COMMA);
        skip_semis(P);
    }
    EXPECT(P, TK_RBRACE, "'}'");
    finish(P, n);
    return n;
}

static Node *parse_import(Parser *P) {
    Token *t = ADV(P);
    Node *n = NN(P, N_IMPORT, t);
    Sym *langs[6];
    int i;
    langs[0] = I_python; langs[1] = I_js; langs[2] = I_c; langs[3] = I_cpp; langs[4] = I_java; langs[5] = I_swift;
    for (i = 0; i < 6; i++) {
        if (CHK(P, TK_IDENT) && C(P)->sym == langs[i] && PK(P, 1)->kind == TK_STR) {
            n->lit = langs[i]->str;
            ADV(P);
            break;
        }
    }
    if (CHK(P, TK_STR)) {
        n->str = wk_strndup(C(P)->s, C(P)->slen);
        ADV(P);
    } else if (CHK(P, TK_IDENT)) {   /* import math; import a.b.c */
        SB b;
        sb_init(&b);
        sb_puts(&b, ADV(P)->sym->name);
        while (CHK(P, TK_DOT) && PK(P, 1)->kind == TK_IDENT) { ADV(P); sb_putc(&b, '.'); sb_puts(&b, ADV(P)->sym->name); }
        n->str = sb_take(&b);
        n->flags |= NF_PAREN;   /* bare identifier import */
    } else pfail(P, C(P), "expected a module path string after 'import', found %s", tok_desc(C(P)));
    if (MATCHKW(P, K_as)) n->name = EXPECT_IDENT(P, "an alias name");
    MATCH(P, TK_SEMI);
    finish(P, n);
    return n;
}

static Node *parse_module(Parser *P) {
    Token *t = ADV(P);
    Node *n = NN(P, N_MODULE, t);
    n->name = EXPECT_IDENT(P, "a module name");
    n->a = parse_block(P);
    finish(P, n);
    return n;
}

static Node *parse_macro(Parser *P) {
    Token *t = ADV(P);
    Node *n = NN(P, N_MACRO, t);
    n->name = EXPECT_IDENT(P, "a macro name");
    EXPECT(P, TK_LPAREN, "'('");
    while (!CHK(P, TK_RPAREN) && !CHK(P, TK_EOF)) {
        sym_push(&n->syms, &n->nsyms, EXPECT_IDENT(P, "a macro parameter"));
        if (!MATCH(P, TK_COMMA)) break;
    }
    EXPECT(P, TK_RPAREN, "')'");
    n->a = parse_block(P);
    finish(P, n);
    return n;
}

/* ── patterns ── */
static Node *parse_pattern_atom(Parser *P) {
    Token *t = C(P);
    Node *n;
    if (t->kind == TK_IDENT && t->sym == S_underscore) { ADV(P); return NN(P, P_WILD, t); }
    if (t->kind == TK_NONE) { ADV(P); return NN(P, P_NONE, t); }
    if (t->kind == TK_KEYWORD && (t->sym == K_some || t->sym == K_ok || t->sym == K_err)) {
        n = NN(P, t->sym == K_some ? P_SOME : t->sym == K_ok ? P_OK : P_ERR, t);
        ADV(P);
        EXPECT(P, TK_LPAREN, "'('");
        if (CHK(P, TK_RPAREN)) n->a = NN(P, P_WILD, C(P));
        else n->a = parse_pattern(P);
        EXPECT(P, TK_RPAREN, "')'");
        return n;
    }
    if (t->kind == TK_INT || t->kind == TK_FLOAT || t->kind == TK_STR || t->kind == TK_BOOL || t->kind == TK_MINUS) {
        Node *lit = parse_unary(P);
        if (CHK(P, TK_DOTDOT) || CHK(P, TK_DOTDOTEQ)) {
            n = NN(P, P_RANGE, t);
            if (ADV(P)->kind == TK_DOTDOTEQ) n->flags |= NF_INCLUSIVE;
            n->a = lit;
            n->b = parse_unary(P);
            return n;
        }
        n = NN(P, P_LIT, t);
        n->a = lit;
        return n;
    }
    if (t->kind == TK_LPAREN || t->kind == TK_LBRACKET) {
        int close = t->kind == TK_LPAREN ? TK_RPAREN : TK_RBRACKET;
        n = NN(P, P_TUPLE, t);
        ADV(P);
        while (!CHK(P, close) && !CHK(P, TK_EOF)) {
            nl_push(&n->l1, parse_pattern(P));
            if (!MATCH(P, TK_COMMA)) break;
        }
        EXPECT(P, close, close == TK_RPAREN ? "')'" : "']'");
        if (t->kind == TK_LPAREN && n->l1.n == 1) return n->l1.items[0];
        return n;
    }
    if (t->kind == TK_IDENT || (t->kind == TK_KEYWORD && t->sym == K_self)) {
        Sym *name = ADV(P)->sym, *qual = NULL;
        while (CHK(P, TK_DOT) && (PK(P, 1)->kind == TK_IDENT)) { ADV(P); qual = name; name = ADV(P)->sym; }
        if (CHK(P, TK_LBRACE) && !P->no_struct) {
            n = NN(P, P_STRUCT, t);
            n->name = name;
            ADV(P);
            while (!CHK(P, TK_RBRACE) && !CHK(P, TK_EOF)) {
                Node *fp;
                Token *ft = C(P);
                Sym *fname;
                if (CHK(P, TK_DOTDOT)) { ADV(P); continue; }
                fname = EXPECT_IDENT(P, "a field name");
                if (MATCH(P, TK_COLON)) fp = parse_pattern(P);
                else { fp = NN(P, P_IDENT, ft); fp->name = fname; }
                fp->str = wk_strdup(fname->name);
                sym_push(&n->syms, &n->nsyms, fname);
                nl_push(&n->l1, fp);
                if (!MATCH(P, TK_COMMA)) break;
            }
            EXPECT(P, TK_RBRACE, "'}'");
            return n;
        }
        if (CHK(P, TK_LPAREN)) {
            n = NN(P, P_ENUM, t);
            n->name = name;
            ADV(P);
            while (!CHK(P, TK_RPAREN) && !CHK(P, TK_EOF)) {
                nl_push(&n->l1, parse_pattern(P));
                if (!MATCH(P, TK_COMMA)) break;
            }
            EXPECT(P, TK_RPAREN, "')'");
            return n;
        }
        n = NN(P, P_IDENT, t);
        n->name = name;
        if (qual) n->flags |= NF_PAREN;   /* qualified: must be a constant/variant */
        return n;
    }
    n = NN(P, P_LIT, t);
    n->a = parse_expr(P);
    return n;
}

static Node *parse_pattern(Parser *P) {
    Token *t = C(P);
    Node *p = parse_pattern_atom(P);
    while (CHK(P, TK_PIPE)) {
        Node *o = NN(P, P_OR, t);
        ADV(P);
        o->a = p;
        o->b = parse_pattern_atom(P);
        p = o;
    }
    return p;
}

/* ── expressions ── */
static int is_expr_start(Token *t) {
    switch (t->kind) {
    case TK_INT: case TK_FLOAT: case TK_STR: case TK_FSTR: case TK_BOOL: case TK_NONE: case TK_IDENT:
    case TK_LPAREN: case TK_LBRACKET: case TK_MINUS: case TK_BANG: case TK_TILDE: case TK_SHELL:
    case TK_SQL: case TK_AMP: case TK_STAR: case TK_PIPE: case TK_PIPEPIPE: case TK_LBRACE: case TK_CHANOP:
        return 1;
    case TK_KEYWORD:
        return t->sym != K_else && t->sym != K_as && t->sym != K_in && t->sym != K_and && t->sym != K_or && t->sym != K_is;
    default: return 0;
    }
}

static Node *parse_expr(Parser *P) {
    Node *left = parse_pipe(P);
    if (CHK(P, TK_QUESTION)) {
        Token *q = C(P);
        if (is_expr_start(PK(P, 1))) {
            Node *n = NN(P, N_TERNARY, q);
            ADV(P);
            n->a = left;
            n->b = parse_pipe(P);
            EXPECT(P, TK_COLON, "':' in ternary expression");
            n->c = parse_pipe(P);
            return n;
        } else {
            Node *n = NN(P, N_PROPAGATE, q);
            ADV(P);
            n->a = left;
            return n;
        }
    }
    return left;
}

static Node *parse_coalesce(Parser *P);
static Node *parse_pipe(Parser *P) {
    Node *left = parse_coalesce(P);
    while (CHK(P, TK_PIPEGT)) {
        Node *n = NN(P, N_PIPE, C(P));
        ADV(P);
        n->a = left;
        n->b = parse_coalesce(P);
        left = n;
    }
    return left;
}

static Node *parse_coalesce(Parser *P) {
    Node *left = parse_or(P);
    while (CHK(P, TK_QQ)) {
        Node *n = NN(P, N_COALESCE, C(P));
        ADV(P);
        n->a = left;
        n->b = parse_or(P);
        left = n;
    }
    return left;
}

static Node *mkbin(Parser *P, Token *t, int op, Node *l, Node *r) {
    Node *n = NN(P, N_BINOP, t);
    n->op = (uint16_t)op;
    n->a = l;
    n->b = r;
    return n;
}

static Node *parse_and(Parser *P);
static Node *parse_or(Parser *P) {
    Node *left = parse_and(P);
    while (CHK(P, TK_PIPEPIPE) || KWD(P, K_or)) {
        Token *t = ADV(P);
        left = mkbin(P, t, TK_PIPEPIPE, left, parse_and(P));
    }
    return left;
}
static Node *parse_equality(Parser *P);
static Node *parse_and(Parser *P) {
    Node *left = parse_equality(P);
    while (CHK(P, TK_AMPAMP) || KWD(P, K_and)) {
        Token *t = ADV(P);
        left = mkbin(P, t, TK_AMPAMP, left, parse_equality(P));
    }
    return left;
}
static Node *parse_comparison(Parser *P);
static Node *parse_equality(Parser *P) {
    Node *left = parse_comparison(P);
    while (CHK(P, TK_EQEQ) || CHK(P, TK_BANGEQ)) {
        Token *t = ADV(P);
        left = mkbin(P, t, t->kind, left, parse_comparison(P));
    }
    return left;
}
static Node *parse_range(Parser *P);
static Node *parse_comparison(Parser *P) {
    Node *left = parse_range(P);
    for (;;) {
        Token *t = C(P);
        if (t->kind == TK_LT || t->kind == TK_GT || t->kind == TK_LTEQ || t->kind == TK_GTEQ) {
            ADV(P);
            left = mkbin(P, t, t->kind, left, parse_range(P));
        } else if (t->kind == TK_KEYWORD && t->sym == K_in) {
            Node *n = NN(P, N_IN, t);
            ADV(P);
            n->a = left;
            n->b = parse_range(P);
            left = n;
        } else if (t->kind == TK_KEYWORD && t->sym == K_not && PK(P, 1)->kind == TK_KEYWORD && PK(P, 1)->sym == K_in) {
            Node *n = NN(P, N_IN, t);
            ADV(P); ADV(P);
            n->flags |= NF_NOT;
            n->a = left;
            n->b = parse_range(P);
            left = n;
        } else if (t->kind == TK_KEYWORD && t->sym == K_is) {
            Node *n = NN(P, N_CAST, t);
            ADV(P);
            n->flags |= NF_NOT;   /* marks 'is' test */
            if (MATCHKW(P, K_not)) n->flags |= NF_SELFMUT;   /* `is not` */
            n->a = left;
            n->type = parse_type(P);
            left = n;
        } else break;
    }
    return left;
}
static Node *parse_bitor(Parser *P);
static Node *parse_range(Parser *P) {
    Node *left;
    Token *t = C(P);
    if (CHK(P, TK_DOTDOT) || CHK(P, TK_DOTDOTEQ)) {   /* ..n */
        Node *n = NN(P, N_RANGE, t);
        if (ADV(P)->kind == TK_DOTDOTEQ) n->flags |= NF_INCLUSIVE;
        n->a = NULL;
        n->b = parse_bitor(P);
        return n;
    }
    left = parse_bitor(P);
    if (CHK(P, TK_DOTDOT) || CHK(P, TK_DOTDOTEQ)) {
        Node *n = NN(P, N_RANGE, C(P));
        if (ADV(P)->kind == TK_DOTDOTEQ) n->flags |= NF_INCLUSIVE;
        n->a = left;
        if (is_expr_start(C(P)) && !CHK(P, TK_LBRACE)) n->b = parse_bitor(P);
        else n->b = NULL;
        return n;
    }
    return left;
}
static Node *parse_bitxor(Parser *P);
static Node *parse_bitor(Parser *P) {
    Node *left = parse_bitxor(P);
    while (CHK(P, TK_PIPE)) {
        Token *t = ADV(P);
        left = mkbin(P, t, TK_PIPE, left, parse_bitxor(P));
    }
    return left;
}
static Node *parse_bitand(Parser *P);
static Node *parse_bitxor(Parser *P) {
    Node *left = parse_bitand(P);
    while (CHK(P, TK_CARET)) {
        Token *t = ADV(P);
        left = mkbin(P, t, TK_CARET, left, parse_bitand(P));
    }
    return left;
}
static Node *parse_shift(Parser *P);
static Node *parse_bitand(Parser *P) {
    Node *left = parse_shift(P);
    while (CHK(P, TK_AMP)) {
        Token *t = ADV(P);
        left = mkbin(P, t, TK_AMP, left, parse_shift(P));
    }
    return left;
}
static Node *parse_add(Parser *P);
static Node *parse_shift(Parser *P) {
    Node *left = parse_add(P);
    while (CHK(P, TK_LSHIFT) || CHK(P, TK_RSHIFT)) {
        Token *t = ADV(P);
        left = mkbin(P, t, t->kind, left, parse_add(P));
    }
    return left;
}
static Node *parse_mul(Parser *P);
static Node *parse_add(Parser *P) {
    Node *left = parse_mul(P);
    while (CHK(P, TK_PLUS) || CHK(P, TK_MINUS)) {
        Token *t = ADV(P);
        left = mkbin(P, t, t->kind, left, parse_mul(P));
    }
    return left;
}
static Node *parse_pow(Parser *P);
static Node *parse_mul(Parser *P) {
    Node *left = parse_pow(P);
    while (CHK(P, TK_STAR) || CHK(P, TK_SLASH) || CHK(P, TK_PERCENT)) {
        Token *t = ADV(P);
        left = mkbin(P, t, t->kind, left, parse_pow(P));
    }
    return left;
}
static Node *parse_cast(Parser *P);
static Node *parse_pow(Parser *P) {
    Node *left = parse_cast(P);
    if (CHK(P, TK_STARSTAR)) {
        Token *t = ADV(P);
        return mkbin(P, t, TK_STARSTAR, left, parse_pow(P));
    }
    return left;
}
static Node *parse_cast(Parser *P) {
    Node *left = parse_unary(P);
    while (KWD(P, K_as)) {
        Node *n = NN(P, N_CAST, C(P));
        ADV(P);
        n->a = left;
        n->type = parse_type(P);
        n->name = n->type->name;
        left = n;
    }
    return left;
}
static Node *parse_postfix(Parser *P);
static Node *parse_unary(Parser *P) {
    Token *t = C(P);
    Node *n;
    if (CHK(P, TK_MINUS) || CHK(P, TK_BANG) || CHK(P, TK_TILDE) || KWD(P, K_not) || CHK(P, TK_PLUS)) {
        int op = t->kind == TK_KEYWORD ? TK_BANG : t->kind;
        ADV(P);
        if (op == TK_PLUS) return parse_unary(P);
        n = NN(P, N_UNARY, t);
        n->op = (uint16_t)op;
        n->a = parse_unary(P);
        /* fold negative literals */
        if (op == TK_MINUS && n->a->kind == N_INT && !(n->a->flags & NF_PAREN)) { n->a->lit.u.i = -n->a->lit.u.i; n->a->line = t->line; n->a->col = t->col; return n->a; }
        if (op == TK_MINUS && n->a->kind == N_FLOAT && !(n->a->flags & NF_PAREN)) { n->a->lit.u.f = -n->a->lit.u.f; n->a->line = t->line; n->a->col = t->col; return n->a; }
        return n;
    }
    if (CHK(P, TK_AMP)) { n = NN(P, N_REF, t); ADV(P); n->a = parse_unary(P); return n; }
    if (CHK(P, TK_STAR)) { n = NN(P, N_DEREF, t); ADV(P); n->a = parse_unary(P); return n; }
    if (CHK(P, TK_CHANOP)) {   /* <-ch  receive */
        Node *callee;
        n = NN(P, N_CALL, t);
        ADV(P);
        callee = NN(P, N_IDENT, t);
        callee->name = sym_c("recv");
        n->a = callee;
        nl_push(&n->l1, parse_unary(P));
        return n;
    }
    if (KWD(P, K_await)) { n = NN(P, N_AWAIT, t); ADV(P); n->a = parse_unary(P); return n; }
    return parse_postfix(P);
}

static void parse_call_args(Parser *P, Node *call) {
    int save = P->no_struct;
    EXPECT(P, TK_LPAREN, "'('");
    P->no_struct = 0;
    while (!CHK(P, TK_RPAREN) && !CHK(P, TK_EOF)) {
        if ((CHK(P, TK_IDENT) || (C(P)->kind == TK_KEYWORD)) && PK(P, 1)->kind == TK_COLON && PK(P, 2)->kind != TK_COLON) {
            Sym *key = ADV(P)->sym;
            ADV(P);
            sym_push(&call->syms, &call->nsyms, key);
            nl_push(&call->l2, parse_expr(P));
        } else {
            Node *arg;
            if (CHK(P, TK_DOTDOT) && PK(P, 1)->kind != TK_RPAREN) {   /* spread ..list */
                Node *sp = NN(P, N_UNARY, C(P));
                ADV(P);
                sp->op = TK_DOTDOT;
                sp->a = parse_expr(P);
                arg = sp;
            } else arg = parse_expr(P);
            nl_push(&call->l1, arg);
        }
        if (!MATCH(P, TK_COMMA)) break;
    }
    EXPECT(P, TK_RPAREN, "')' to close argument list");
    P->no_struct = save;
}

static int postfix_q_is_propagate(Parser *P) {
    Token *n = PK(P, 1);
    switch (n->kind) {
    case TK_SEMI: case TK_RPAREN: case TK_RBRACKET: case TK_RBRACE: case TK_COMMA: case TK_DOT: case TK_QDOT:
    case TK_EOF: case TK_PLUS: case TK_STAR: case TK_SLASH: case TK_PERCENT: case TK_EQEQ: case TK_BANGEQ:
    case TK_LT: case TK_GT: case TK_LTEQ: case TK_GTEQ: case TK_AMPAMP: case TK_PIPEGT: case TK_QQ:
    case TK_QUESTION: case TK_COLON: case TK_FATARROW: case TK_EQ: case TK_DOTDOT: case TK_DOTDOTEQ:
    case TK_STARSTAR:
        return 1;
    case TK_KEYWORD:
        return n->sym == K_else || n->sym == K_as || n->sym == K_and || n->sym == K_or;
    default:
        return n->line != C(P)->line;
    }
}

static Node *parse_postfix(Parser *P) {
    Node *e = parse_primary(P);
    for (;;) {
        Token *t = C(P);
        if (MATCH(P, TK_DOT)) {
            Node *m = NN(P, N_MEMBER, t);
            Token *mt = C(P);
            if (mt->kind == TK_IDENT || mt->kind == TK_KEYWORD) m->name = ADV(P)->sym;
            else if (mt->kind == TK_INT) { char buf[32]; snprintf(buf, sizeof buf, "%lld", (long long)mt->i); m->name = sym_c(buf); ADV(P); }
            else if (mt->kind == TK_BOOL || mt->kind == TK_NONE) m->name = ADV(P)->sym;
            else pfail(P, mt, "expected a member name after '.', found %s", tok_desc(mt));
            m->a = e;
            e = m;
        } else if (MATCH(P, TK_QDOT)) {
            if (CHK(P, TK_LBRACKET)) {
                Node *m = NN(P, N_OPTINDEX, t);
                ADV(P);
                m->a = e;
                m->b = parse_expr(P);
                EXPECT(P, TK_RBRACKET, "']'");
                e = m;
            } else {
                Node *m = NN(P, N_OPTMEMBER, t);
                Token *mt = C(P);
                if (mt->kind == TK_IDENT || mt->kind == TK_KEYWORD) m->name = ADV(P)->sym;
                else pfail(P, mt, "expected a member name after '?.', found %s", tok_desc(mt));
                m->a = e;
                e = m;
            }
        } else if (CHK(P, TK_LBRACKET) && t->line == P->toks[P->pos - 1].line) {
            Node *start = NULL, *end = NULL, *step = NULL;
            int is_slice = 0;
            int save = P->no_struct;
            ADV(P);
            P->no_struct = 0;
            if (CHK(P, TK_COLON)) {
                is_slice = 1;
                ADV(P);
                if (!CHK(P, TK_RBRACKET) && !CHK(P, TK_COLON)) end = parse_expr(P);
                if (MATCH(P, TK_COLON) && !CHK(P, TK_RBRACKET)) step = parse_expr(P);
            } else if (CHK(P, TK_DCOLON)) {
                is_slice = 1;
                ADV(P);
                if (!CHK(P, TK_RBRACKET)) step = parse_expr(P);
            } else {
                start = parse_expr(P);
                if (MATCH(P, TK_COLON)) {
                    is_slice = 1;
                    if (!CHK(P, TK_RBRACKET) && !CHK(P, TK_COLON)) end = parse_expr(P);
                    if (MATCH(P, TK_COLON) && !CHK(P, TK_RBRACKET)) step = parse_expr(P);
                } else if (MATCH(P, TK_DCOLON)) {
                    is_slice = 1;
                    if (!CHK(P, TK_RBRACKET)) step = parse_expr(P);
                }
            }
            EXPECT(P, TK_RBRACKET, "']'");
            P->no_struct = save;
            if (is_slice) {
                Node *s = NN(P, N_SLICE, t);
                s->a = e; s->b = start; s->c = end; s->d = step;
                e = s;
            } else {
                Node *ix = NN(P, N_INDEX, t);
                ix->a = e; ix->b = start;
                e = ix;
            }
        } else if (CHK(P, TK_LPAREN) && t->line == P->toks[P->pos - 1].line) {
            Node *c = NN(P, N_CALL, t);
            c->a = e;
            parse_call_args(P, c);
            /* trailing closure: f(x) |y| { ... } is not supported; keep simple */
            e = c;
        } else if (CHK(P, TK_CHANOP)) {
            ADV(P);
            e = mkbin(P, t, TK_CHANOP, e, parse_expr(P));
        } else if (CHK(P, TK_QUESTION) && postfix_q_is_propagate(P)) {
            Node *n = NN(P, N_PROPAGATE, t);
            ADV(P);
            n->a = e;
            e = n;
        } else break;
    }
    return e;
}

static Node *build_template(Parser *P, Token *t, int kind);

static int looks_like_struct_lit(Parser *P) {
    /* at '{' after an identifier */
    Token *n1 = PK(P, 1), *n2 = PK(P, 2);
    if (P->no_struct) return 0;
    if (n1->kind == TK_RBRACE) return 1;
    if (n1->kind == TK_IDENT && n2->kind == TK_COLON && PK(P, 3)->kind != TK_COLON) return 1;
    if (n1->kind == TK_IDENT && (n2->kind == TK_COMMA || n2->kind == TK_RBRACE)) {
        const char *nm = P->toks[P->pos - 1].sym ? P->toks[P->pos - 1].sym->name : "";
        return nm[0] >= 'A' && nm[0] <= 'Z';
    }
    if (n1->kind == TK_DOTDOT) return 1;
    return 0;
}

static Node *parse_struct_lit(Parser *P, Sym *name, Token *t) {
    Node *n = NN(P, N_STRUCTLIT, t);
    n->name = name;
    EXPECT(P, TK_LBRACE, "'{'");
    skip_semis(P);
    while (!CHK(P, TK_RBRACE) && !CHK(P, TK_EOF)) {
        Token *ft = C(P);
        Sym *fname;
        Node *val;
        if (MATCH(P, TK_DOTDOT)) { n->a = parse_expr(P); MATCH(P, TK_COMMA); continue; }  /* ..base */
        fname = EXPECT_IDENT(P, "a field name");
        if (MATCH(P, TK_COLON)) val = parse_expr(P);
        else { val = NN(P, N_IDENT, ft); val->name = fname; }
        sym_push(&n->syms, &n->nsyms, fname);
        nl_push(&n->l1, val);
        if (!MATCH(P, TK_COMMA)) skip_semis(P);
        skip_semis(P);
    }
    EXPECT(P, TK_RBRACE, "'}' to close struct literal");
    return n;
}

static Node *parse_closure_params(Parser *P, Token *t) {
    Node *n = NN(P, N_CLOSURE, t);
    if (MATCH(P, TK_PIPEPIPE)) { /* no params */ }
    else {
        EXPECT(P, TK_PIPE, "'|'");
        while (!CHK(P, TK_PIPE) && !CHK(P, TK_EOF)) {
            Node *pp = NN(P, N_PARAM, C(P));
            if (C(P)->kind == TK_KEYWORD && C(P)->sym == K_self) pp->name = ADV(P)->sym;
            else if (CHK(P, TK_LPAREN)) {   /* |(a, b)| destructuring */
                ADV(P);
                pp->name = sym_c("__tuple_param");
                while (!CHK(P, TK_RPAREN) && !CHK(P, TK_EOF)) { sym_push(&pp->syms, &pp->nsyms, EXPECT_IDENT(P, "a name")); if (!MATCH(P, TK_COMMA)) break; }
                EXPECT(P, TK_RPAREN, "')'");
            } else pp->name = EXPECT_IDENT(P, "a closure parameter");
            if (MATCH(P, TK_COLON)) pp->type = parse_type(P);
            if (MATCH(P, TK_EQ)) pp->a = parse_or(P);
            nl_push(&n->l1, pp);
            if (!MATCH(P, TK_COMMA)) break;
        }
        EXPECT(P, TK_PIPE, "'|' to close closure parameters");
    }
    if (MATCH(P, TK_ARROW)) n->type = parse_type(P);
    if (CHK(P, TK_LBRACE)) n->a = parse_block(P);
    else n->a = parse_expr(P);
    finish(P, n);
    return n;
}

static Node *try_map_or_block(Parser *P, Token *t) {
    int save_pos = P->pos;
    jmp_buf jb, *outer = P->jb;
    Diag *save_err = P->err;
    Diag dummy;
    volatile int ok = 0;
    Node *volatile result = NULL;
    memset(&dummy, 0, sizeof dummy);
    /* map literal: {} or { expr: expr, ... } */
    if (PK(P, 1)->kind == TK_RBRACE) {
        Node *m = NN(P, N_MAP, t);
        ADV(P); ADV(P);
        return m;
    }
    P->jb = &jb;
    P->err = &dummy;
    if (setjmp(jb) == 0) {
        Node *m = NN(P, N_MAP, t);
        int sns = P->no_struct;
        ADV(P);
        P->no_struct = 0;
        skip_semis(P);
        while (!CHK(P, TK_RBRACE) && !CHK(P, TK_EOF)) {
            Node *k, *v;
            if ((CHK(P, TK_IDENT) || CHK(P, TK_KEYWORD)) && PK(P, 1)->kind == TK_COLON && 0) {
                k = NULL;
            }
            k = parse_expr(P);
            EXPECT(P, TK_COLON, "':'");
            v = parse_expr(P);
            nl_push(&m->l1, k);
            nl_push(&m->l2, v);
            skip_semis(P);
            if (!MATCH(P, TK_COMMA)) break;
            skip_semis(P);
        }
        skip_semis(P);
        EXPECT(P, TK_RBRACE, "'}'");
        P->no_struct = sns;
        result = m;
        ok = 1;
    }
    P->jb = outer;
    P->err = save_err;
    if (dummy.message) free(dummy.message);
    if (ok) return result;
    P->pos = save_pos;
    P->pending_gt = 0;
    return parse_block(P);
}

static Node *parse_primary(Parser *P) {
    Token *t = C(P);
    Node *n;
    switch (t->kind) {
    case TK_INT: ADV(P); n = NN(P, N_INT, t); n->lit = v_int(t->i); return n;
    case TK_FLOAT: ADV(P); n = NN(P, N_FLOAT, t); n->lit = v_float(t->f); return n;
    case TK_BOOL: ADV(P); n = NN(P, N_BOOL, t); n->lit = v_bool((int)t->i); return n;
    case TK_NONE: ADV(P); return NN(P, N_NONE, t);
    case TK_STR: ADV(P); n = NN(P, N_STR, t); n->lit = pin_str(t->s, t->slen); return n;
    case TK_FSTR: ADV(P); return build_template(P, t, N_FSTR);
    case TK_SHELL: ADV(P); return build_template(P, t, N_SHELL);
    case TK_SQL: ADV(P); return build_template(P, t, N_SQL);
    default: break;
    }
    if (t->kind == TK_KEYWORD) {
        Sym *k = t->sym;
        if (k == K_some || k == K_ok || k == K_err) {
            n = NN(P, k == K_some ? N_SOME : k == K_ok ? N_OK : N_ERR, t);
            ADV(P);
            if (!CHK(P, TK_LPAREN)) {   /* bare `ok` / `some` as a value: treat as identifier */
                n->kind = N_IDENT;
                n->name = k;
                return n;
            }
            ADV(P);
            if (CHK(P, TK_RPAREN)) n->a = NN(P, N_NONE, C(P));
            else n->a = parse_expr(P);
            EXPECT(P, TK_RPAREN, "')'");
            return n;
        }
        if (k == K_self || k == K_super || k == K_new) { ADV(P); n = NN(P, N_IDENT, t); n->name = k; return n; }
        if (k == K_chan) {
            Node *callee;
            ADV(P);
            if (MATCH(P, TK_LT)) { parse_type(P); expect_gt(P); }
            n = NN(P, N_CALL, t);
            callee = NN(P, N_IDENT, t);
            callee->name = I_chan;
            n->a = callee;
            parse_call_args(P, n);
            return n;
        }
        if (k == K_match) {
            ADV(P);
            n = NN(P, N_MATCH, t);
            P->no_struct++;
            n->a = parse_expr(P);
            P->no_struct--;
            EXPECT(P, TK_LBRACE, "'{' to start match arms");
            skip_semis(P);
            while (!CHK(P, TK_RBRACE) && !CHK(P, TK_EOF)) {
                Node *arm = NN(P, N_ARM, C(P));
                int sns = P->no_struct;
                P->no_struct = 0;
                arm->a = parse_pattern(P);
                if (MATCHKW(P, K_if)) arm->b = parse_expr(P);
                EXPECT(P, TK_FATARROW, "'=>' after match pattern");
                if (CHK(P, TK_LBRACE)) arm->c = parse_block(P);
                else if (C(P)->kind == TK_KEYWORD && (C(P)->sym == K_break || C(P)->sym == K_continue || C(P)->sym == K_return))
                    arm->c = parse_stmt(P);
                else arm->c = parse_expr(P);
                P->no_struct = sns;
                finish(P, arm);
                nl_push(&n->l1, arm);
                MATCH(P, TK_COMMA);
                skip_semis(P);
            }
            EXPECT(P, TK_RBRACE, "'}' to close match");
            finish(P, n);
            return n;
        }
        if (k == K_if) {
            Node *s = parse_stmt(P);
            return s;
        }
        if (k == K_spawn) {
            ADV(P);
            n = NN(P, N_SPAWN, t);
            n->a = parse_postfix(P);
            return n;
        }
        if (k == K_comptime) {
            ADV(P);
            n = NN(P, N_COMPTIME, t);
            n->a = parse_expr(P);
            return n;
        }
        if (k == K_fn && PK(P, 1)->kind == TK_LPAREN) {   /* anonymous function */
            ADV(P);
            n = NN(P, N_CLOSURE, t);
            parse_params(P, n);
            if (MATCH(P, TK_ARROW)) n->type = parse_type(P);
            n->a = parse_block(P);
            finish(P, n);
            return n;
        }
        if (k == K_async && PK(P, 1)->kind == TK_KEYWORD && PK(P, 1)->sym == K_fn) { ADV(P); return parse_primary(P); }
    }
    if (t->kind == TK_PIPE || t->kind == TK_PIPEPIPE) return parse_closure_params(P, t);
    if (t->kind == TK_LPAREN) {
        int save = P->no_struct;
        ADV(P);
        P->no_struct = 0;
        if (CHK(P, TK_RPAREN)) { ADV(P); P->no_struct = save; return NN(P, N_TUPLE, t); }
        n = parse_expr(P);
        if (MATCH(P, TK_COMMA)) {
            Node *tup = NN(P, N_TUPLE, t);
            nl_push(&tup->l1, n);
            while (!CHK(P, TK_RPAREN) && !CHK(P, TK_EOF)) {
                nl_push(&tup->l1, parse_expr(P));
                if (!MATCH(P, TK_COMMA)) break;
            }
            EXPECT(P, TK_RPAREN, "')'");
            P->no_struct = save;
            return tup;
        }
        EXPECT(P, TK_RPAREN, "')'");
        P->no_struct = save;
        n->flags |= NF_PAREN;
        return n;
    }
    if (t->kind == TK_LBRACKET) {
        int save = P->no_struct;
        n = NN(P, N_ARRAY, t);
        ADV(P);
        P->no_struct = 0;
        while (!CHK(P, TK_RBRACKET) && !CHK(P, TK_EOF)) {
            if (CHK(P, TK_DOTDOT) && is_expr_start(PK(P, 1))) {
                Node *sp = NN(P, N_UNARY, C(P));
                ADV(P);
                sp->op = TK_DOTDOT;
                sp->a = parse_expr(P);
                nl_push(&n->l1, sp);
            } else nl_push(&n->l1, parse_expr(P));
            if (!MATCH(P, TK_COMMA)) break;
        }
        EXPECT(P, TK_RBRACKET, "']' to close list");
        P->no_struct = save;
        return n;
    }
    if (t->kind == TK_LBRACE) return try_map_or_block(P, t);
    if (t->kind == TK_IDENT) {
        ADV(P);
        if (t->sym == I_sizeof && CHK(P, TK_LPAREN) && PK(P, 1)->kind == TK_IDENT && PK(P, 2)->kind == TK_RPAREN) {
            ADV(P);
            n = NN(P, N_SIZEOF, t);
            n->name = ADV(P)->sym;
            ADV(P);
            return n;
        }
        if (CHK(P, TK_LT) && t->sym->name[0] >= 'A' && t->sym->name[0] <= 'Z') {
            /* explicit generic arguments: Stack<int>.new(), Box<str> { ... } — skipped at run time */
            int k = P->pos, depth = 0, ok = 0;
            for (; k < P->n; k++) {
                int kk = P->toks[k].kind;
                if (kk == TK_LT) depth++;
                else if (kk == TK_GT) depth--;
                else if (kk == TK_RSHIFT) depth -= 2;
                else if (!(kk == TK_IDENT || kk == TK_COMMA || kk == TK_LBRACKET || kk == TK_RBRACKET || kk == TK_QUESTION ||
                           (kk == TK_KEYWORD && P->toks[k].sym == K_fn) || kk == TK_NONE)) break;
                if (depth <= 0) {
                    int nk = k + 1 < P->n ? P->toks[k + 1].kind : TK_EOF;
                    ok = depth == 0 && (nk == TK_DOT || nk == TK_LPAREN || nk == TK_LBRACE || nk == TK_DCOLON);
                    break;
                }
            }
            if (ok) P->pos = k + 1;
        }
        if (CHK(P, TK_LBRACE) && looks_like_struct_lit(P)) return parse_struct_lit(P, t->sym, t);
        n = NN(P, N_IDENT, t);
        n->name = t->sym;
        return n;
    }
    if (t->kind == TK_RAWBLOCK) pfail(P, t, "unexpected block");
    pfail(P, t, "unexpected %s", tok_desc(t));
}

/* find the ':' that starts a format spec: top level, not '::', not a ternary colon */
static size_t find_spec_colon(const char *s, size_t len) {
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

static PLAT_NORETURN void part_fail(Parser *P, Part *pt, const char *msg) {
    if (P->err) {
        P->err->severity = "error"; P->err->code = "syntax";
        P->err->message = wk_strdup(msg);
        P->err->file = P->file; P->err->line = pt->line; P->err->col = pt->col;
    }
    longjmp(*P->jb, 1);
}

/* parse an f-string / template expression part with optional `=`, `!r` and `:spec` */
static Node *parse_part(Parser *P, Part *pt, int allow_spec) {
    Diag d;
    size_t used = 0, elen = pt->len, colon;
    const char *s = pt->text;
    Node *e, *fp;
    memset(&d, 0, sizeof d);
    fp = node_new(N_FPART, pt->line, pt->col);
    fp->file = P->file;
    if (allow_spec) {
        colon = find_spec_colon(s, pt->len);
        if (colon != (size_t)-1) {
            fp->str = wk_strndup(s + colon + 1, pt->len - colon - 1);
            fp->slen = pt->len - colon - 1;
            elen = colon;
        }
    }
    while (elen && (s[elen - 1] == ' ' || s[elen - 1] == '\t' || s[elen - 1] == '\n' || s[elen - 1] == '\r')) elen--;
    if (elen >= 2 && s[elen - 2] == '!' && (s[elen - 1] == 'r' || s[elen - 1] == 's')) {
        fp->op = (uint16_t)s[elen - 1];
        elen -= 2;
    }
    while (elen && (s[elen - 1] == ' ' || s[elen - 1] == '\t')) elen--;
    if (elen && s[elen - 1] == '=' && (elen < 2 || (s[elen - 2] != '=' && s[elen - 2] != '!' && s[elen - 2] != '<' && s[elen - 2] != '>'))) {
        fp->flags |= NF_PUB;   /* self-documenting {x=} */
        fp->lit = pin_str(s, elen);
        elen--;
        if (!fp->op) fp->op = 'r';
    }
    {
        size_t lead = 0;
        while (lead < elen && (s[lead] == ' ' || s[lead] == '\t' || s[lead] == '\n')) lead++;
        if (lead == elen) part_fail(P, pt, "empty expression in string interpolation '{}'");
    }
    e = parse_expr_string(s, elen, P->file, pt->line, pt->col, &d, &used);
    if (!e) {
        if (P->err) *P->err = d;
        longjmp(*P->jb, 1);
    }
    while (used < elen && (s[used] == ' ' || s[used] == '\t' || s[used] == '\n' || s[used] == '\r')) used++;
    if (used < elen) {
        char buf[200];
        snprintf(buf, sizeof buf, "invalid interpolation '{%.*s}': unexpected '%.*s'",
                 (int)(pt->len > 60 ? 60 : pt->len), pt->text, (int)(elen - used > 20 ? 20 : elen - used), s + used);
        part_fail(P, pt, buf);
    }
    fp->a = e;
    return fp;
}

static Node *build_template(Parser *P, Token *t, int kind) {
    Node *n = NN(P, kind, t);
    int i;
    for (i = 0; i < t->nparts; i++) {
        Part *pt = &t->parts[i];
        if (pt->is_expr) nl_push(&n->l1, parse_part(P, pt, kind == N_FSTR));
        else {
            Node *s = NN(P, N_STR, t);
            s->lit = pin_str(pt->text, pt->len);
            nl_push(&n->l1, s);
        }
    }
    return n;
}

/* ═══════════════════════════ entry points ═════════════════════════════ */
static void free_tokens(Lexer *L) {
    int i, j;
    for (i = 0; i < L->ntoks; i++) {
        Token *t = &L->toks[i];
        free(t->s);
        for (j = 0; j < t->nparts; j++) free(t->parts[j].text);
        free(t->parts);
    }
    free(L->toks);
}

Program *parse_program(const char *src, size_t len, const char *file, int keep_comments, Diag *err) {
    Lexer L;
    Parser P;
    jmp_buf jb;
    Program *prog = NULL;
    Node *volatile root = NULL;
    kw_init();
    memset(&L, 0, sizeof L);
    L.src = src; L.len = len; L.line = 1; L.col = 1; L.file = file; L.err = err; L.jb = &jb;
    L.keep_comments = keep_comments;
    L.last_tok_line = 0;
    if (err) memset(err, 0, sizeof *err);
    if (setjmp(jb) != 0) { free_tokens(&L); return NULL; }
    lex_all(&L);
    memset(&P, 0, sizeof P);
    P.toks = L.toks; P.n = L.ntoks; P.file = file; P.src = src; P.srclen = len; P.err = err; P.jb = &jb;
    if (setjmp(jb) != 0) { free_tokens(&L); return NULL; }
    root = node_new(N_PROGRAM, 1, 1);
    root->file = file;
    skip_semis(&P);
    while (!CHK(&P, TK_EOF)) {
        nl_push(&((Node *)root)->l1, parse_stmt(&P));
        skip_semis(&P);
    }
    prog = (Program *)calloc(1, sizeof(Program));
    prog->root = root;
    prog->file = file;
    prog->source = wk_strndup(src, len);
    prog->comments = L.comments;
    prog->ncomments = L.ncom;
    free_tokens(&L);
    return prog;
}

Node *parse_expr_string(const char *src, size_t len, const char *file, int line, int col, Diag *err, size_t *consumed) {
    Lexer L;
    Parser P;
    jmp_buf jb;
    Node *volatile e = NULL;
    kw_init();
    memset(&L, 0, sizeof L);
    L.src = src; L.len = len; L.line = 1; L.col = 1; L.file = file; L.err = err; L.jb = &jb;
    if (err) memset(err, 0, sizeof *err);
    if (setjmp(jb) != 0) {
        free_tokens(&L);
        if (err) { err->line += line - 1; if (err->line == line) err->col += col - 1; }
        return NULL;
    }
    lex_all(&L);
    memset(&P, 0, sizeof P);
    P.toks = L.toks; P.n = L.ntoks; P.file = file; P.src = src; P.srclen = len; P.err = err; P.jb = &jb;
    P.line_off = line - 1;
    P.col_off = col - 1;
    e = parse_expr(&P);
    if (consumed) *consumed = P.toks[P.pos].pos;
    free_tokens(&L);
    return e;
}

/* ═══════════════════════════ AST utilities ════════════════════════════ */
static void nl_clone(NodeList *dst, const NodeList *src) {
    int i;
    memset(dst, 0, sizeof *dst);
    for (i = 0; i < src->n; i++) nl_push(dst, node_clone(src->items[i]));
}

Node *node_clone(Node *n) {
    Node *c;
    if (!n) return NULL;
    c = (Node *)malloc(sizeof(Node));
    *c = *n;
    c->a = node_clone(n->a);
    c->b = node_clone(n->b);
    c->c = node_clone(n->c);
    c->d = node_clone(n->d);
    nl_clone(&c->l1, &n->l1);
    nl_clone(&c->l2, &n->l2);
    nl_clone(&c->l3, &n->l3);
    if (n->nsyms) { c->syms = (Sym **)malloc(sizeof(Sym *) * n->nsyms); memcpy(c->syms, n->syms, sizeof(Sym *) * n->nsyms); }
    return c;
}

const char *node_kind_name(int kind) {
    static const char *names[] = {
        "int literal", "float literal", "bool literal", "string literal", "none", "f-string", "interpolation",
        "list literal", "map literal", "tuple", "shell command", "sql query", "pyblock",
        "identifier", "member access", "index", "slice", "optional member", "optional index",
        "binary operation", "unary operation", "call", "closure", "ternary", "cast", "pipe", "some", "ok", "err",
        "? propagation", "await", "reference", "dereference", "sizeof", "struct literal", "range", "?? coalesce",
        "comptime", "spawn", "in test",
        "block", "let", "const", "assignment", "expression", "return", "break", "continue", "defer", "go",
        "if", "while", "do-while", "for-in", "for", "match", "match arm", "unsafe", "receive",
        "_", "literal pattern", "binding pattern", "range pattern", "tuple pattern", "struct pattern",
        "ok pattern", "err pattern", "some pattern", "none pattern", "enum pattern", "or pattern",
        "parameter", "function", "field", "struct", "impl", "class", "interface", "enum", "variant",
        "import", "module", "macro", "actor", "program"
    };
    if (kind < 0 || kind >= (int)(sizeof names / sizeof names[0])) return "node";
    return names[kind];
}

const char *tok_op_str(int op) {
    switch (op) {
    case TK_PLUS: return "+"; case TK_MINUS: return "-"; case TK_STAR: return "*"; case TK_SLASH: return "/";
    case TK_PERCENT: return "%"; case TK_STARSTAR: return "**"; case TK_AMP: return "&"; case TK_PIPE: return "|";
    case TK_CARET: return "^"; case TK_TILDE: return "~"; case TK_LSHIFT: return "<<"; case TK_RSHIFT: return ">>";
    case TK_AMPAMP: return "&&"; case TK_PIPEPIPE: return "||"; case TK_BANG: return "!"; case TK_EQ: return "=";
    case TK_EQEQ: return "=="; case TK_BANGEQ: return "!="; case TK_LT: return "<"; case TK_GT: return ">";
    case TK_LTEQ: return "<="; case TK_GTEQ: return ">="; case TK_PLUSEQ: return "+="; case TK_MINUSEQ: return "-=";
    case TK_STAREQ: return "*="; case TK_SLASHEQ: return "/="; case TK_PERCENTEQ: return "%=";
    case TK_STARSTAREQ: return "**="; case TK_AMPEQ: return "&="; case TK_PIPEEQ: return "|=";
    case TK_CARETEQ: return "^="; case TK_LSHIFTEQ: return "<<="; case TK_RSHIFTEQ: return ">>=";
    case TK_ARROW: return "->"; case TK_FATARROW: return "=>"; case TK_PIPEGT: return "|>"; case TK_CHANOP: return "<-";
    case TK_QUESTION: return "?"; case TK_QDOT: return "?."; case TK_QQ: return "??"; case TK_COLON: return ":";
    case TK_DCOLON: return "::"; case TK_SEMI: return ";"; case TK_COMMA: return ","; case TK_DOT: return ".";
    case TK_DOTDOT: return ".."; case TK_DOTDOTEQ: return "..="; case TK_AT: return "@"; case TK_LPAREN: return "(";
    case TK_RPAREN: return ")"; case TK_LBRACE: return "{"; case TK_RBRACE: return "}"; case TK_LBRACKET: return "[";
    case TK_RBRACKET: return "]"; case TK_HASH: return "#"; case TK_IN: return "in"; case TK_NOTIN: return "not in";
    default: return "?";
    }
}
