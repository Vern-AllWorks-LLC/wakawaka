/* waka.h — core definitions of the WakaWaka interpreter (pure C99). */
#ifndef WAKA_H
#define WAKA_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <setjmp.h>
#include "plat.h"

#define WAKA_VERSION "2.2.1"

struct SB;

/* ═══════════════════════════ values ═══════════════════════════════════ */
typedef enum {
    T_NONE = 0, T_BOOL, T_INT, T_FLOAT,          /* immediates */
    T_STR, T_LIST, T_TUPLE, T_MAP, T_RANGE,
    T_SOME, T_OK, T_ERR,
    T_FUNC, T_BUILTIN, T_BOUND, T_CLASS, T_INST, T_MODULE,
    T_CHAN, T_TENSOR, T_DUAL, T_NATIVE,
    T__COUNT
} VType;

typedef struct Value {
    uint32_t t;
    uint32_t aux;
    union { int64_t i; double f; void *p; } u;
} Value;

typedef struct Sym Sym;
typedef struct Str { int64_t len; uint32_t hash; int32_t cplen; char data[1]; } Str;
typedef struct List { int64_t len, cap; Value *items; } List;
typedef struct Tuple { int64_t len; Value items[1]; } Tuple;
typedef struct MapEnt { Value k, v; uint64_t h; } MapEnt;
typedef struct Map { int64_t len, used, cap, icap; MapEnt *ents; int32_t *idx; } Map;
typedef struct Range { int64_t start, end, step; int inclusive; } Range;
typedef struct Box { Value v; } Box;

typedef struct Ctx Ctx;
typedef struct Interp Interp;
typedef struct Env Env;
typedef struct Node Node;
typedef struct Class Class;

/* builtin calling convention: positional args plus keyword args */
typedef struct Args {
    int argc; Value *argv;
    int nkw; Sym **kwn; Value *kwv;
} Args;
typedef Value (*BuiltinFn)(Ctx *T, Value self, Args *a);

typedef struct Builtin { Sym *name; BuiltinFn fn; Value self; void *data; } Builtin;
typedef struct Func {
    Sym *name;
    Node *decl;        /* FnDecl or Closure node */
    Env *env;          /* captured environment */
    Class *owner;      /* class that defines this method (for super) */
    Map *memo;         /* @memoize cache */
    int flags;
} Func;
typedef struct Bound { Value fn; Value self; } Bound;

typedef struct Slot { Sym *name; uint32_t flags; Value v; } Slot;
enum { SLOT_CONST = 1 };
struct Env { Env *parent; int n, cap; Slot *slots; int32_t *idx; int icap; };

struct Class {
    Sym *name;
    Class *parent;
    int nmethods, capm; Slot *methods;
    int nstatics, caps; Slot *statics;   /* enum variants, constants */
    Node *decl;                          /* ClassDecl/StructDecl/ActorDecl/EnumDecl */
    Env *env;                            /* definition env (for field defaults) */
    int flags;
    int nvariant_fields;                 /* enum variant arity */
    Class *enum_of;                      /* variant -> enum */
};
enum { CLS_ABSTRACT = 1, CLS_ACTOR = 2, CLS_STRUCT = 4, CLS_ENUM = 8, CLS_VARIANT = 16, CLS_INTERFACE = 32 };

typedef struct Chan Chan;
typedef struct Inst {
    Class *cls;
    int n, cap;
    Slot *fields;
    Chan *mailbox;     /* actors */
} Inst;

typedef struct Module { Sym *name; Env *env; int flags; } Module;

struct Chan {
    plat_mutex m;
    plat_cond c;
    Value *buf;        /* ring buffer (GC block) */
    int64_t cap, head, count;
    int closed, waiters_recv, waiters_send;
    int64_t bounded;   /* 0 = unbounded */
};

typedef struct Tensor { int ndim; int64_t shape[8]; int64_t size; double *data; } Tensor;
typedef struct Dual { double val, deriv; } Dual;

/* native objects (file handles, db, http responses, pipelines …) */
typedef struct NativeType NativeType;
struct NativeType {
    const char *name;
    Value (*getattr)(Ctx *T, Value self, Sym *name, int *found);
    void (*finalize)(void *obj);
    void (*tostr)(Ctx *T, Value self, struct SB *sb);
};
typedef struct Native { const NativeType *type; void *ptr; Value data; Value extra; } Native;

/* ── constructors for immediates ── */
static inline Value v_none(void) { Value v; v.t = T_NONE; v.aux = 0; v.u.i = 0; return v; }
static inline Value v_bool(int b) { Value v; v.t = T_BOOL; v.aux = 0; v.u.i = b ? 1 : 0; return v; }
static inline Value v_int(int64_t i) { Value v; v.t = T_INT; v.aux = 0; v.u.i = i; return v; }
static inline Value v_float(double f) { Value v; v.t = T_FLOAT; v.aux = 0; v.u.f = f; return v; }
static inline Value v_obj(uint32_t t, void *p) { Value v; v.t = t; v.aux = 0; v.u.p = p; return v; }
#define NONEV v_none()
#define IS(v, ty) ((v).t == (ty))
#define AS_STR(v) ((Str *)(v).u.p)
#define AS_LIST(v) ((List *)(v).u.p)
#define AS_TUPLE(v) ((Tuple *)(v).u.p)
#define AS_MAP(v) ((Map *)(v).u.p)
#define AS_RANGE(v) ((Range *)(v).u.p)
#define AS_BOX(v) ((Box *)(v).u.p)
#define AS_FUNC(v) ((Func *)(v).u.p)
#define AS_BUILTIN(v) ((Builtin *)(v).u.p)
#define AS_BOUND(v) ((Bound *)(v).u.p)
#define AS_CLASS(v) ((Class *)(v).u.p)
#define AS_INST(v) ((Inst *)(v).u.p)
#define AS_MODULE(v) ((Module *)(v).u.p)
#define AS_CHAN(v) ((Chan *)(v).u.p)
#define AS_TENSOR(v) ((Tensor *)(v).u.p)
#define AS_DUAL(v) ((Dual *)(v).u.p)
#define AS_NATIVE(v) ((Native *)(v).u.p)
#define IS_NUM(v) ((v).t == T_INT || (v).t == T_FLOAT || (v).t == T_BOOL)

/* ═══════════════════════════ symbols ══════════════════════════════════ */
struct Sym { uint32_t hash; uint32_t len; Sym *next; Value str; char name[1]; };
Sym *sym_intern(const char *s, size_t len);
Sym *sym_c(const char *s);
#define SYMNAME(s) ((s)->name)
/* frequently used symbols */
extern Sym *S_self, *S_super, *S_new, *S_value, *S_len, *S_main, *S_run, *S_send, *S_underscore,
           *S_key, *S_reverse, *S_sep, *S_end, *S_memoize, *S_deprecated, *S_variant, *S_default, *S_init,
           *S_message, *S_text, *S_name, *S_description, *S_fn, *S_tools, *S_model, *S_system;

/* ═══════════════════════════ GC ═══════════════════════════════════════ */
enum { GC_SCAN = 0, GC_ATOMIC = 1 };
enum { FIN_NONE = 0, FIN_CHAN, FIN_NATIVE, FIN__COUNT };
void  gc_init(void);
void *gc_alloc(size_t size, int atomic);               /* zeroed */
void *gc_alloc_fin(size_t size, int atomic, int fin);
void *gc_realloc(void *p, size_t newsize, int atomic);
void  gc_pin(void *p);                                  /* never collect */
void  gc_unpin(void *p);
void  gc_add_root(void *start, size_t len);             /* scan this memory range conservatively */
void  gc_remove_root(void *start);
void  gc_collect(void);
size_t gc_heap_bytes(void);
void  gc_set_limit(size_t bytes);                       /* 0 = none */
extern volatile int gc_over_limit;

/* ── threads & GIL ── */
typedef struct WThread WThread;
void gil_acquire(WThread *t);
void gil_release(WThread *t);
void gil_yield(WThread *t);
extern volatile int gil_waiters;
WThread *thread_register(void *stack_base);
void thread_unregister(WThread *t);
WThread *thread_current(void);
/* Release the GIL around a blocking region (records the stack for the GC). */
#define BLOCKING_BEGIN(T) gil_release((T)->th)
#define BLOCKING_END(T)   gil_acquire((T)->th)

/* ═══════════════════════════ strings / buffers ════════════════════════ */
typedef struct SB { char *buf; size_t len, cap; } SB;   /* malloc-backed string builder */
void sb_init(SB *b);
void sb_free(SB *b);
void sb_putc(SB *b, char c);
void sb_put(SB *b, const char *s, size_t n);
void sb_puts(SB *b, const char *s);
void sb_printf(SB *b, const char *fmt, ...);
char *sb_take(SB *b);    /* returns malloc'd NUL-terminated buffer */

Value str_new(const char *s, size_t len);
Value str_c(const char *s);
Value str_fmt(const char *fmt, ...);
Value str_from_sb(SB *b);
uint32_t str_hash(Str *s);
int64_t str_cplen(Str *s);
int  str_eq_c(Value v, const char *s);
char *wk_strdup(const char *s);
char *wk_strndup(const char *s, size_t n);
const char *cstr(Value v);             /* NUL-terminated pointer into a Str value (strings only) */

/* ═══════════════════════════ collections ══════════════════════════════ */
Value list_new(int64_t cap);
void  list_push(Value l, Value v);
Value list_from(Value *items, int64_t n);
Value tuple_new(int64_t n);
Value tuple_from(Value *items, int64_t n);
Value map_new(void);
int   map_get(Ctx *T, Value m, Value k, Value *out);
int   map_set(Ctx *T, Value m, Value k, Value v);   /* returns 0, or -1 on unhashable key (error set) */
int   map_del(Ctx *T, Value m, Value k, Value *out);
Value map_get_c(Value m, const char *k);           /* NONE if missing */
void  map_set_c(Value m, const char *k, Value v);
int   map_iter(Value m, int64_t *pos, Value *k, Value *v);  /* iterate live entries */
Value range_new(int64_t a, int64_t b, int64_t step, int inclusive);
Value box_new(uint32_t t, Value v);
int64_t range_len(Range *r);
int64_t range_at(Range *r, int64_t i);

/* ═══════════════════════════ AST ══════════════════════════════════════ */
typedef struct NodeList { int n, cap; Node **items; } NodeList;
typedef struct TypeAnn {
    Sym *name;
    struct TypeAnn **params; int nparams;
    int nullable, pointer, ref, array;
    int64_t array_size;
    int line, col;
} TypeAnn;

typedef enum {
    /* literals */
    N_INT, N_FLOAT, N_BOOL, N_STR, N_NONE, N_FSTR, N_FPART, N_ARRAY, N_MAP, N_TUPLE,
    N_SHELL, N_SQL, N_PYBLOCK,
    /* access */
    N_IDENT, N_MEMBER, N_INDEX, N_SLICE, N_OPTMEMBER, N_OPTINDEX,
    /* expressions */
    N_BINOP, N_UNARY, N_CALL, N_CLOSURE, N_TERNARY, N_CAST, N_PIPE, N_SOME, N_OK, N_ERR,
    N_PROPAGATE, N_AWAIT, N_REF, N_DEREF, N_SIZEOF, N_STRUCTLIT, N_RANGE, N_COALESCE,
    N_COMPTIME, N_SPAWN, N_IN,
    /* statements */
    N_BLOCK, N_LET, N_CONST, N_ASSIGN, N_EXPR, N_RETURN, N_BREAK, N_CONTINUE, N_DEFER, N_GO,
    N_IF, N_WHILE, N_DOWHILE, N_FORIN, N_FORC, N_MATCH, N_ARM, N_UNSAFE, N_RECEIVE,
    /* patterns */
    P_WILD, P_LIT, P_IDENT, P_RANGE, P_TUPLE, P_STRUCT, P_OK, P_ERR, P_SOME, P_NONE, P_ENUM, P_OR,
    /* declarations */
    N_PARAM, N_FN, N_FIELD, N_STRUCT, N_IMPL, N_CLASS, N_INTERFACE, N_ENUM, N_VARIANT,
    N_IMPORT, N_MODULE, N_MACRO, N_ACTOR, N_PROGRAM,
    N__COUNT
} NodeKind;

/* node flags */
enum {
    NF_MUTABLE = 1, NF_INCLUSIVE = 2, NF_ASYNC = 4, NF_ABSTRACT = 8, NF_OVERRIDE = 16,
    NF_VARIADIC = 32, NF_PUB = 64, NF_HASBODY = 128, NF_NOT = 256, NF_SELFMUT = 512,
    NF_PAREN = 1024, NF_STATIC = 2048
};

struct Node {
    uint16_t kind;
    uint16_t op;          /* operator token kind */
    int flags;
    int line, col, eline; /* eline: last line of the construct */
    Sym *name;
    Node *a, *b, *c, *d;
    NodeList l1, l2, l3;
    Sym **syms; int nsyms;
    Value lit;
    TypeAnn *type;
    char *str; size_t slen;
    Sym **decos; int ndecos;
    const char *file;
};

typedef struct Comment { int line, col, own_line; char *text; } Comment;

typedef struct Program {
    Node *root;            /* N_PROGRAM */
    const char *file;
    char *source;
    Comment *comments; int ncomments;
} Program;

typedef struct Diag {
    const char *severity;  /* "error" | "warning" | "info" */
    const char *code;
    char *message;
    char *hint;
    const char *file;
    int line, col;
} Diag;

/* Parse source. On error returns NULL and fills *err (message malloc'd). keep_comments for the formatter. */
Program *parse_program(const char *src, size_t len, const char *file, int keep_comments, Diag *err);
Node *parse_expr_string(const char *src, size_t len, const char *file, int line, int col, Diag *err, size_t *consumed);
Node *node_new(int kind, int line, int col);
void nl_push(NodeList *l, Node *n);
Node *node_clone(Node *n);
const char *node_kind_name(int kind);
const char *tok_op_str(int op);

/* ═══════════════════════════ interpreter ══════════════════════════════ */
typedef enum { SIG_NONE = 0, SIG_RETURN, SIG_BREAK, SIG_CONTINUE, SIG_ERROR, SIG_PANIC, SIG_EXIT, SIG_DIE } Sig;

typedef struct Frame { const char *fn; const char *file; int line; } Frame;
#define MAX_TRACE 64

typedef struct Defer { Node *expr; Env *env; Value fn; Value *args; int argc; struct Defer *next; } Defer;

struct Ctx {
    Interp *I;
    WThread *th;
    Sig sig;
    Value sigval;         /* return value / exit code / panic payload */
    Sym *label;           /* break/continue label */
    Value errmsg;         /* error message (Str) */
    const char *errkind;  /* "runtime", "type", "name", "index", "value", "io", "permission", "limit" */
    const char *errfile;
    int errline, errcol;
    const char *file;
    int line, col;
    int depth;
    Frame trace[MAX_TRACE]; int ntrace;   /* snapshot at error time */
    Frame stack[MAX_TRACE]; int nstack;   /* live call stack (top MAX_TRACE frames) */
    Defer *defers;        /* current function's defer list */
    unsigned ticks;
    Value self_cls_hint;
};

/* output sink (stdout capture for web server / --json mode) */
typedef struct Sink {
    FILE *f;               /* when non-NULL writes go here */
    SB  *buf;              /* otherwise appended here */
    size_t limit, written; /* max bytes (0 = unlimited) */
    int truncated;
    plat_mutex *lock;
    void (*cb)(void *ud, int stream, const char *data, size_t len);   /* embedding: live output */
    void *cb_ud;
} Sink;

typedef struct Policy {
    int sandbox;           /* deny everything not explicitly allowed */
    int allow_shell, allow_net, allow_ffi, allow_env, allow_write, allow_read;
    char **read_paths; int nread;     /* allowed prefixes when sandboxed */
    char **write_paths; int nwrite;
    double timeout;
    size_t max_memory;
    size_t max_output;
    int64_t max_steps;
    int64_t steps;
    double deadline;       /* monotonic seconds; 0 = none */
    volatile int interrupt;  /* set from another thread to stop the running code */
    int embedded;            /* libwaka: word denials for app developers, not CLI flags */
} Policy;

/* embedding: an HTTP transport supplied by the host application (used for http:// and https://) */
struct HttpRes;
typedef int (*HttpHookFn)(void *ud, const char *method, const char *url, char **hdrs, int nh,
                          const char *body, size_t blen, double timeout,
                          int *status, SB *headers, SB *resp_body, char *err, size_t errlen);
extern HttpHookFn g_http_hook;
extern void *g_http_hook_ud;

struct Interp {
    Env *globals;
    Env *builtins;
    const char *file;     /* main file */
    char *source;
    char **src_lines; int nsrc_lines;
    Sink out, err;
    Policy *policy;
    Value modules;        /* path -> module cache (map) */
    Value argv;           /* list of program args */
    Value user;           /* per-interpreter extras (web request etc) */
    int web_mode;
    int json_mode;
    int color;
    uint64_t rng[4];
    int max_depth;
    Value macros;         /* name -> Node* wrapper */
    Program **programs; int nprograms;   /* keep parsed modules alive */
    plat_mutex out_lock;
    int exit_code;
    Value dbs;
};

/* lifecycle */
Interp *interp_new(const char *file, const char *source, Policy *pol);
void interp_set_args(Interp *I, int argc, char **argv);
Ctx *ctx_new(Interp *I, WThread *th);
/* Run a program; returns 0 on success; on failure T->sig != SIG_NONE */
int interp_run(Ctx *T, Program *p, Env *env);
Value interp_eval_repl(Ctx *T, Program *p, int *has_value);
void interp_expand_macros(Interp *I, Program *p);
void interp_print_error(Ctx *T, FILE *f, int color);
char *interp_error_json(Ctx *T);
void interp_error_text(Ctx *T, SB *sb, int color);

/* evaluation */
Value eval(Ctx *T, Node *n, Env *env);
void exec_stmt(Ctx *T, Node *n, Env *env);
Value call_value(Ctx *T, Value fn, Args *a);
Value call0(Ctx *T, Value fn);
Value call1(Ctx *T, Value fn, Value a);
Value call2(Ctx *T, Value fn, Value a, Value b);
Value get_attr(Ctx *T, Value obj, Sym *name);
int   set_attr(Ctx *T, Value obj, Sym *name, Value v);
Value index_get(Ctx *T, Value obj, Value idx);
Value binop(Ctx *T, int op, Value a, Value b);
int   value_equal(Value a, Value b);
int   value_compare(Ctx *T, Value a, Value b, int *ok);  /* <0, 0, >0 */
int   truthy(Value v);
Value instantiate(Ctx *T, Class *cls, Args *a);

/* environments */
Env  *env_new(Env *parent);
Slot *env_find(Env *e, Sym *name);
Slot *env_find_local(Env *e, Sym *name);
void  env_define(Env *e, Sym *name, Value v, int flags);
int   env_assign(Ctx *T, Env *e, Sym *name, Value v);

/* errors */
Value rt_error(Ctx *T, const char *fmt, ...);
Value rt_error_kind(Ctx *T, const char *kind, const char *fmt, ...);
Value rt_panic(Ctx *T, const char *fmt, ...);
#define ERR(T) ((T)->sig != SIG_NONE)
#define CHECK(T) do { if ((T)->sig) return NONEV; } while (0)
#define CHECKV(T) do { if ((T)->sig) return; } while (0)

/* printing */
void value_str(Ctx *T, Value v, SB *sb);      /* str() semantics */
void value_repr(Ctx *T, Value v, SB *sb);     /* repr() semantics */
Value to_str(Ctx *T, Value v);
const char *type_name(Value v);
void fmt_float(double d, SB *sb);              /* Python-compatible repr of a float */
int  format_spec(Ctx *T, Value v, const char *spec, size_t speclen, SB *sb);  /* 0 ok, -1 error */
void sink_write(Interp *I, int err, const char *s, size_t n);
uint64_t value_hash(Value v, int *ok);

/* builtins & modules */
Value mk_builtin(const char *name, BuiltinFn fn, Value self);
Value mk_builtin_sym(Sym *name, BuiltinFn fn, Value self);
void  builtins_install(Interp *I);
Module *module_new(const char *name);
void  module_add(Module *m, const char *name, Value v);
void  module_fn(Module *m, const char *name, BuiltinFn fn);
Value native_new(const NativeType *t, void *ptr);
Value builtin_method(Ctx *T, Value obj, Sym *name, Args *a, int *found);
Value kwarg(Args *a, const char *name);   /* NONE-with-aux=1 when missing */
int   has_kw(Args *a, const char *name);
Value argn(Args *a, int i, const char *kwname);   /* positional i, or keyword */
int   arg_present(Args *a, int i, const char *kwname);
int64_t arg_int(Ctx *T, Args *a, int i, const char *kwname, int64_t def);
double  arg_float(Ctx *T, Args *a, int i, const char *kwname, double def);
const char *arg_str(Ctx *T, Args *a, int i, const char *kwname, const char *def);
Value want_list(Ctx *T, Value v, const char *what);
double num_f(Value v);
int64_t num_i(Value v);
Value iter_to_list(Ctx *T, Value v);
Value deep_copy(Ctx *T, Value v);

/* module installers (each in its own file) */
void mod_core_install(Interp *I);      /* math stats rand time os file fs json csv yaml regex crypto */
void mod_ml_install(Interp *I);        /* tensor ad pipeline model ml DataFrame plot gpu */
void mod_net_install(Interp *I);       /* http sql ai */
void mod_ffi_install(Interp *I);       /* py jvm node + import python/js/c/cpp/java/swift */
Value ffi_import(Ctx *T, const char *lang, const char *path);
int   ffi_pyblock(Ctx *T, const char *code, Env *env);
Value ffi_binop(Ctx *T, int op, Value a, Value b, int *handled);
Value ffi_call(Ctx *T, Value fn, Args *a, int *handled);
Value ffi_getattr(Ctx *T, Value obj, Sym *name, int *handled);
int   ffi_setattr(Ctx *T, Value obj, Sym *name, Value v);
Value ffi_index(Ctx *T, Value obj, Value idx, int *handled);
int   ffi_setindex(Ctx *T, Value obj, Value idx, Value v);
Value ffi_iter_list(Ctx *T, Value obj, int *handled);
Value tensor_binop(Ctx *T, int op, Value a, Value b, int *handled);
Value tensor_new(int ndim, const int64_t *shape);
Value json_parse(Ctx *T, const char *s, size_t len);
void  json_write(Ctx *T, Value v, SB *sb, int indent, int depth, int sort_keys);
void  json_escape(SB *sb, const char *s, size_t n);
Value sql_query_value(Ctx *T, Value text, Value params);
Value http_request(Ctx *T, const char *method, const char *url, Value headers, const char *body, size_t blen, double timeout);

/* policy checks: return 0 if allowed, else set error and return -1 */
int policy_check(Ctx *T, const char *cap, const char *detail);
int policy_path(Ctx *T, const char *path, int write);

/* time-outs / limits */
void interp_tick(Ctx *T);
/* virtual files embedded by `waka build` (NULL when not embedded) */
extern const char *(*wk_vfs_read)(const char *path, size_t *len);
void wk_put_utf8(SB *b, uint32_t cp);
Value import_wk_module(Ctx *T, const char *path, const char *from_file);

/* misc helpers */
uint64_t rng_next(Interp *I);
double rng_float(Interp *I);
void rng_seed(Interp *I, uint64_t seed);
char *read_text_file(Ctx *T, const char *path, size_t *len);
const char *path_basename(const char *p);

/* tokens shared between lexer, parser and evaluator (operator kinds) */
enum {
    TK_EOF = 0, TK_INT, TK_FLOAT, TK_STR, TK_FSTR, TK_BOOL, TK_NONE, TK_IDENT, TK_KEYWORD,
    TK_PLUS, TK_MINUS, TK_STAR, TK_SLASH, TK_PERCENT, TK_STARSTAR,
    TK_AMP, TK_PIPE, TK_CARET, TK_TILDE, TK_LSHIFT, TK_RSHIFT,
    TK_AMPAMP, TK_PIPEPIPE, TK_BANG,
    TK_EQ, TK_EQEQ, TK_BANGEQ, TK_LT, TK_GT, TK_LTEQ, TK_GTEQ,
    TK_PLUSEQ, TK_MINUSEQ, TK_STAREQ, TK_SLASHEQ, TK_PERCENTEQ, TK_STARSTAREQ,
    TK_AMPEQ, TK_PIPEEQ, TK_CARETEQ, TK_LSHIFTEQ, TK_RSHIFTEQ,
    TK_ARROW, TK_FATARROW, TK_PIPEGT, TK_CHANOP,
    TK_QUESTION, TK_QDOT, TK_QQ,
    TK_COLON, TK_DCOLON, TK_SEMI, TK_COMMA, TK_DOT, TK_DOTDOT, TK_DOTDOTEQ, TK_AT,
    TK_LPAREN, TK_RPAREN, TK_LBRACE, TK_RBRACE, TK_LBRACKET, TK_RBRACKET,
    TK_SHELL, TK_SQL, TK_HASH, TK_RAWBLOCK, TK_IN, TK_NOTIN,
    TK__COUNT
};

/* agent / CLI */
int agent_mcp_main(int argc, char **argv);
int agent_repl_jsonl(Policy *pol);
const char *docs_topic(const char *topic);
void docs_list(SB *sb);
int fmt_source(const char *src, size_t len, const char *file, SB *out, Diag *err);
int check_program(Program *p, Diag **diags, int *ndiags);
void diag_json(SB *sb, const Diag *d);
int serve_main(const char *root, const char *host, int port, Policy *pol, int quiet);

#endif
