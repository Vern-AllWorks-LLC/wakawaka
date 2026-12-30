/* mod_ffi.c — foreign interop: Python (libpython loaded at runtime), Node.js bridge, C libraries,
 * Java/Swift via their toolchains; plus dispatch of generic hooks for native objects. */
#include "waka.h"
#include <ctype.h>

#define A0 argn(a, 0, NULL)
#define FN(name) static Value name(Ctx *T, Value self, Args *a)

extern Value pipeline_iter_list(Ctx *T, Value v, int *handled);
extern Value df_iter_list(Ctx *T, Value v, int *handled);
extern Value df_index(Ctx *T, Value v, Value idx, int *handled);
extern Value file_handle_lines(Ctx *T, Value v, int *handled);
extern Value regex_call(Ctx *T, Value obj, Args *a, int *handled);
extern Value import_wk_module(Ctx *T, const char *path, const char *from_file);

/* ═══════════════════════════ bytes ════════════════════════════════════ */
static Value bytes_getattr(Ctx *T, Value self, Sym *name, int *found);
static void bytes_tostr(Ctx *T, Value self, SB *sb) {
    Str *s = AS_STR(AS_NATIVE(self)->data);
    int64_t i;
    (void)T;
    sb_puts(sb, "b\"");
    for (i = 0; i < s->len; i++) {
        unsigned char c = (unsigned char)s->data[i];
        if (c >= 32 && c < 127 && c != '"' && c != '\\') sb_putc(sb, (char)c);
        else sb_printf(sb, "\\x%02x", c);
    }
    sb_putc(sb, '"');
}
const NativeType BYTES_T = { "bytes", bytes_getattr, NULL, bytes_tostr };
Value bytes_new(Value str) { Value v = native_new(&BYTES_T, NULL); AS_NATIVE(v)->data = str; return v; }
FN(by_decode) { (void)T; (void)a; return AS_NATIVE(self)->data; }
FN(by_len) { (void)T; (void)a; return v_int(AS_STR(AS_NATIVE(self)->data)->len); }
FN(by_toList) {
    Str *s = AS_STR(AS_NATIVE(self)->data);
    Value l = list_new(s->len);
    int64_t i;
    (void)T; (void)a;
    for (i = 0; i < s->len; i++) list_push(l, v_int((unsigned char)s->data[i]));
    return l;
}
FN(by_hex) {
    Str *s = AS_STR(AS_NATIVE(self)->data);
    SB sb;
    int64_t i;
    (void)T; (void)a;
    sb_init(&sb);
    for (i = 0; i < s->len; i++) sb_printf(&sb, "%02x", (unsigned char)s->data[i]);
    return str_from_sb(&sb);
}
static Value bytes_getattr(Ctx *T, Value self, Sym *name, int *found) {
    (void)T;
    *found = 1;
    if (!strcmp(name->name, "decode")) return mk_builtin_sym(name, by_decode, self);
    if (!strcmp(name->name, "toList")) return mk_builtin_sym(name, by_toList, self);
    if (!strcmp(name->name, "hex")) return mk_builtin_sym(name, by_hex, self);
    if (!strcmp(name->name, "len")) { Args z; memset(&z, 0, sizeof z); return by_len(T, self, &z); }
    *found = 0;
    return NONEV;
}

/* ═══════════════════════════ Python ═══════════════════════════════════ */
typedef struct _object PyObj;
typedef intptr_t Py_ssize_t_;
static struct {
    int tried, ok;
    char err[1024];
    void *lib;
    void (*InitializeEx)(int);
    int (*IsInitialized)(void);
    int (*GILState_Ensure)(void);
    void (*GILState_Release)(int);
    void *(*Eval_SaveThread)(void);
    PyObj *(*Import_ImportModule)(const char *);
    PyObj *(*GetAttrString)(PyObj *, const char *);
    int (*SetAttrString)(PyObj *, const char *, PyObj *);
    PyObj *(*Call)(PyObj *, PyObj *, PyObj *);
    PyObj *(*Tuple_New)(Py_ssize_t_);
    int (*Tuple_SetItem)(PyObj *, Py_ssize_t_, PyObj *);
    Py_ssize_t_ (*Tuple_Size)(PyObj *);
    PyObj *(*Tuple_GetItem)(PyObj *, Py_ssize_t_);
    PyObj *(*Dict_New)(void);
    int (*Dict_SetItem)(PyObj *, PyObj *, PyObj *);
    int (*Dict_SetItemString)(PyObj *, const char *, PyObj *);
    int (*Dict_Next)(PyObj *, Py_ssize_t_ *, PyObj **, PyObj **);
    PyObj *(*List_New)(Py_ssize_t_);
    int (*List_SetItem)(PyObj *, Py_ssize_t_, PyObj *);
    Py_ssize_t_ (*List_Size)(PyObj *);
    PyObj *(*List_GetItem)(PyObj *, Py_ssize_t_);
    PyObj *(*Long_FromLongLong)(long long);
    long long (*Long_AsLongLong)(PyObj *);
    PyObj *(*Float_FromDouble)(double);
    double (*Float_AsDouble)(PyObj *);
    PyObj *(*Bool_FromLong)(long);
    PyObj *(*Unicode_FromStringAndSize)(const char *, Py_ssize_t_);
    const char *(*Unicode_AsUTF8AndSize)(PyObj *, Py_ssize_t_ *);
    PyObj *(*Str)(PyObj *);
    void (*DecRef)(PyObj *);
    void (*IncRef)(PyObj *);
    PyObj *(*Err_Occurred)(void);
    void (*Err_Fetch)(PyObj **, PyObj **, PyObj **);
    void (*Err_Clear)(void);
    PyObj *(*GetItem)(PyObj *, PyObj *);
    int (*SetItem)(PyObj *, PyObj *, PyObj *);
    PyObj *(*RichCompare)(PyObj *, PyObj *, int);
    PyObj *(*Num[7])(PyObj *, PyObj *);
    PyObj *(*Power)(PyObj *, PyObj *, PyObj *);
    PyObj *(*GetIter)(PyObj *);
    PyObj *(*Iter_Next)(PyObj *);
    PyObj *(*Run_String)(const char *, int, PyObj *, PyObj *);
    int (*IsInstance)(PyObj *, PyObj *);
    int (*IsTrue)(PyObj *);
    int (*Callable_Check)(PyObj *);
    PyObj *(*Bytes_FromStringAndSize)(const char *, Py_ssize_t_);
    int (*Bytes_AsStringAndSize)(PyObj *, char **, Py_ssize_t_ *);
    PyObj *(*Type)(PyObj *);
    PyObj *None, *True, *False, *TLong, *TFloat, *TUnicode, *TBool, *TList, *TTuple, *TDict, *TBytes, *TModule;
    PyObj *builtins;
} py;

static void py_find_and_init(void);

static PyObj *py_sym_obj(const char *n) { return (PyObj *)plat_dlsym(py.lib, n); }

static int py_load(void) {
    if (py.tried) return py.ok;
    py.tried = 1;
    py_find_and_init();
    return py.ok;
}

/* ask the user's python3 for its shared library and sys.path */
static char *py_probe(char **paths_json) {
    static const char *script =
        "import sys,os,sysconfig,json\n"
        "c=[]\n"
        "if os.name=='nt':\n"
        "  c.append(os.path.join(sys.base_prefix,'python%d%d.dll'%sys.version_info[:2]))\n"
        "  c.append(os.path.join(os.path.dirname(sys.executable),'python%d%d.dll'%sys.version_info[:2]))\n"
        "else:\n"
        "  v=sysconfig.get_config_var\n"
        "  for d in [v('LIBDIR'),v('LIBPL'),os.path.join(sys.base_prefix,'lib')]:\n"
        "    for l in [v('LDLIBRARY'),v('INSTSONAME'),'libpython%d.%d.so'%sys.version_info[:2],'libpython%d.%d.dylib'%sys.version_info[:2],'libpython%d.%d.so.1.0'%sys.version_info[:2]]:\n"
        "      if d and l: c.append(os.path.join(d,l))\n"
        "  if v('PYTHONFRAMEWORKPREFIX'): c.append(os.path.join(v('PYTHONFRAMEWORKPREFIX'),v('LDLIBRARY') or ''))\n"
        "lib=next((p for p in c if p and os.path.isfile(p)),'')\n"
        "print(json.dumps({'lib':lib,'path':sys.path,'home':sys.base_prefix}))\n";
    const char *cands[] = { "python3", "python", NULL };
    char *exe = NULL;
    int i;
    const char *env = getenv("WAKA_PYTHON");
    *paths_json = NULL;
    if (env && *env) exe = wk_strdup(env);
    for (i = 0; !exe && cands[i]; i++) exe = plat_which(cands[i]);
    if (!exe) return NULL;
    {
        const char *argv[4];
        plat_proc_result r;
        char *out = NULL;
        argv[0] = exe; argv[1] = "-c"; argv[2] = script; argv[3] = NULL;
        plat_run(argv, NULL, NULL, 0, 30, 0, 0, &r);
        if (r.status == 0 && r.outlen) out = wk_strndup(r.out, r.outlen);
        plat_proc_result_free(&r);
        free(exe);
        *paths_json = out;
        return out;
    }
}

static const char *json_str_field(const char *js, const char *key, char *buf, size_t bl) {
    const char *p;
    char pat[64];
    size_t o = 0;
    snprintf(pat, sizeof pat, "\"%s\": \"", key);
    p = strstr(js, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p && *p != '"' && o < bl - 1) {
        if (*p == '\\' && p[1]) { p++; if (*p == 'n') buf[o++] = '\n'; else buf[o++] = *p; p++; continue; }
        buf[o++] = *p++;
    }
    buf[o] = 0;
    return buf;
}

static void py_find_and_init(void) {
    const char *env = getenv("WAKA_LIBPYTHON");
    char *probe = NULL, *pj = NULL;
    char lib[2048] = "", home[2048] = "";
    int g;
    if (env && *env) snprintf(lib, sizeof lib, "%s", env);
    probe = py_probe(&pj);
    if (!lib[0] && probe) json_str_field(probe, "lib", lib, sizeof lib);
    if (probe) json_str_field(probe, "home", home, sizeof home);
    if (!lib[0]) {
        snprintf(py.err, sizeof py.err, "%s", probe ? "found python3 but no shared libpython (it may be statically linked); set WAKA_LIBPYTHON to a libpython3.x shared library"
                                                   : "python3 was not found on PATH; install Python 3 or set WAKA_PYTHON / WAKA_LIBPYTHON");
        free(probe);
        return;
    }
    py.lib = plat_dlopen(lib);
    if (!py.lib) { snprintf(py.err, sizeof py.err, "cannot load %s: %s", lib, plat_dlerror()); free(probe); return; }
#define PS(f, n) *(void **)&py.f = plat_dlsym(py.lib, n)
    PS(InitializeEx, "Py_InitializeEx"); PS(IsInitialized, "Py_IsInitialized"); PS(GILState_Ensure, "PyGILState_Ensure");
    PS(GILState_Release, "PyGILState_Release"); PS(Eval_SaveThread, "PyEval_SaveThread");
    PS(Import_ImportModule, "PyImport_ImportModule"); PS(GetAttrString, "PyObject_GetAttrString");
    PS(SetAttrString, "PyObject_SetAttrString"); PS(Call, "PyObject_Call"); PS(Tuple_New, "PyTuple_New");
    PS(Tuple_SetItem, "PyTuple_SetItem"); PS(Tuple_Size, "PyTuple_Size"); PS(Tuple_GetItem, "PyTuple_GetItem");
    PS(Dict_New, "PyDict_New"); PS(Dict_SetItem, "PyDict_SetItem"); PS(Dict_SetItemString, "PyDict_SetItemString");
    PS(Dict_Next, "PyDict_Next"); PS(List_New, "PyList_New"); PS(List_SetItem, "PyList_SetItem"); PS(List_Size, "PyList_Size");
    PS(List_GetItem, "PyList_GetItem"); PS(Long_FromLongLong, "PyLong_FromLongLong"); PS(Long_AsLongLong, "PyLong_AsLongLong");
    PS(Float_FromDouble, "PyFloat_FromDouble"); PS(Float_AsDouble, "PyFloat_AsDouble"); PS(Bool_FromLong, "PyBool_FromLong");
    PS(Unicode_FromStringAndSize, "PyUnicode_FromStringAndSize"); PS(Unicode_AsUTF8AndSize, "PyUnicode_AsUTF8AndSize");
    PS(Str, "PyObject_Str"); PS(DecRef, "Py_DecRef"); PS(IncRef, "Py_IncRef"); PS(Err_Occurred, "PyErr_Occurred");
    PS(Err_Fetch, "PyErr_Fetch"); PS(Err_Clear, "PyErr_Clear"); PS(GetItem, "PyObject_GetItem"); PS(SetItem, "PyObject_SetItem");
    PS(RichCompare, "PyObject_RichCompare"); PS(Num[0], "PyNumber_Add"); PS(Num[1], "PyNumber_Subtract");
    PS(Num[2], "PyNumber_Multiply"); PS(Num[3], "PyNumber_TrueDivide"); PS(Num[4], "PyNumber_Remainder");
    PS(Num[5], "PyNumber_MatrixMultiply"); PS(Num[6], "PyNumber_FloorDivide"); PS(Power, "PyNumber_Power");
    PS(GetIter, "PyObject_GetIter"); PS(Iter_Next, "PyIter_Next"); PS(Run_String, "PyRun_String");
    PS(IsInstance, "PyObject_IsInstance"); PS(IsTrue, "PyObject_IsTrue"); PS(Callable_Check, "PyCallable_Check");
    PS(Bytes_FromStringAndSize, "PyBytes_FromStringAndSize");
    PS(Bytes_AsStringAndSize, "PyBytes_AsStringAndSize");
    PS(Type, "PyObject_Type");
#undef PS
    py.None = py_sym_obj("_Py_NoneStruct"); py.True = py_sym_obj("_Py_TrueStruct"); py.False = py_sym_obj("_Py_FalseStruct");
    py.TLong = py_sym_obj("PyLong_Type"); py.TFloat = py_sym_obj("PyFloat_Type"); py.TUnicode = py_sym_obj("PyUnicode_Type");
    py.TBool = py_sym_obj("PyBool_Type"); py.TList = py_sym_obj("PyList_Type"); py.TTuple = py_sym_obj("PyTuple_Type");
    py.TDict = py_sym_obj("PyDict_Type"); py.TBytes = py_sym_obj("PyBytes_Type"); py.TModule = py_sym_obj("PyModule_Type");
    if (!py.InitializeEx || !py.GILState_Ensure || !py.Run_String || !py.None || !py.TLong || !py.Unicode_AsUTF8AndSize) {
        snprintf(py.err, sizeof py.err, "%s does not export the Python C API", lib);
        free(probe);
        return;
    }
    if (home[0] && !getenv("PYTHONHOME")) {
        /* only needed when the library cannot find its own stdlib; harmless otherwise */
    }
    if (!py.IsInitialized()) {
        py.InitializeEx(0);
        py.Eval_SaveThread();
    }
    g = py.GILState_Ensure();
    {
        PyObj *sys = py.Import_ImportModule("sys");
        if (sys && probe) {
            /* adopt the interpreter's sys.path so venv/site-packages work */
            const char *p = strstr(probe, "\"path\": ");
            if (p) {
                const char *s = p + 8, *e = strstr(s, "], \"home\"");
                if (e) {
                    SB code;
                    PyObj *glob = py.Dict_New(), *r;
                    sb_init(&code);
                    sb_puts(&code, "import sys\nfor _p in ");
                    sb_put(&code, s, (size_t)(e - s + 1));
                    sb_puts(&code, ":\n    if _p not in sys.path: sys.path.append(_p)\n");
                    py.Dict_SetItemString(glob, "__builtins__", py.Import_ImportModule("builtins"));
                    r = py.Run_String(code.buf, 257 /* Py_file_input */, glob, glob);
                    if (r) py.DecRef(r); else py.Err_Clear();
                    py.DecRef(glob);
                    sb_free(&code);
                }
            }
            py.DecRef(sys);
        }
        py.builtins = py.Import_ImportModule("builtins");
    }
    py.GILState_Release(g);
    free(probe);
    (void)pj;
    py.ok = 1;
}

/* ── proxies ── */
static void pyobj_fin(void *p) {
    if (py.ok && p) {
        int g = py.GILState_Ensure();
        py.DecRef((PyObj *)p);
        py.GILState_Release(g);
    }
}
static void pyobj_tostr(Ctx *T, Value self, SB *sb);
static const NativeType PYOBJ_T = { "pyobject", NULL, pyobj_fin, pyobj_tostr };
#define IS_PY(v) ((v).t == T_NATIVE && AS_NATIVE(v)->type == &PYOBJ_T)
#define PYO(v) ((PyObj *)AS_NATIVE(v)->ptr)

static Value py_error(Ctx *T, const char *what) {
    PyObj *t = NULL, *v = NULL, *tb = NULL;
    SB sb;
    Value m;
    py.Err_Fetch(&t, &v, &tb);
    sb_init(&sb);
    sb_printf(&sb, "Python error in %s: ", what);
    if (t) {
        PyObj *n = py.GetAttrString(t, "__name__");
        if (n) { Py_ssize_t_ l; const char *s = py.Unicode_AsUTF8AndSize(n, &l); if (s) { sb_put(&sb, s, (size_t)l); sb_puts(&sb, ": "); } py.DecRef(n); }
        else py.Err_Clear();
    }
    if (v) {
        PyObj *s = py.Str(v);
        if (s) { Py_ssize_t_ l; const char *c = py.Unicode_AsUTF8AndSize(s, &l); if (c) sb_put(&sb, c, (size_t)l); py.DecRef(s); }
    }
    if (t) py.DecRef(t);
    if (v) py.DecRef(v);
    if (tb) py.DecRef(tb);
    py.Err_Clear();
    m = str_from_sb(&sb);
    return rt_error_kind(T, "ffi", "%s", AS_STR(m)->data);
}

static Value py_wrap(PyObj *o) { Value v = native_new(&PYOBJ_T, o); return v; }   /* steals reference */
static Value py_to_wk(Ctx *T, PyObj *o, int depth);
static PyObj *wk_to_py(Ctx *T, Value v, int depth);

static int py_is(PyObj *o, PyObj *type) { return type && py.IsInstance(o, type) == 1; }
static int py_is_exact(PyObj *o, PyObj *type) {
    PyObj *t;
    int r;
    if (!type || !py.Type) return py_is(o, type);
    t = py.Type(o);
    r = t == type;
    if (t) py.DecRef(t);
    return r;
}

/* convert, consuming the reference */
static Value py_take(Ctx *T, PyObj *o) {
    Value r;
    if (!o) return NONEV;
    r = py_to_wk(T, o, 0);
    if (!IS_PY(r) || PYO(r) != o) py.DecRef(o);
    return r;
}

static Value py_to_wk(Ctx *T, PyObj *o, int depth) {
    if (!o || o == py.None) return NONEV;
    if (depth > 40) { py.IncRef(o); return py_wrap(o); }
    if (o == py.True) return v_bool(1);
    if (o == py.False) return v_bool(0);
    if (py_is(o, py.TBool)) return v_bool(py.IsTrue(o));
    if (py_is(o, py.TLong)) {
        long long x = py.Long_AsLongLong(o);
        if (x == -1 && py.Err_Occurred()) { py.Err_Clear(); return v_float(py.Float_AsDouble(o)); }
        return v_int(x);
    }
    if (py_is(o, py.TFloat)) return v_float(py.Float_AsDouble(o));
    if (py_is(o, py.TUnicode)) { Py_ssize_t_ l; const char *s = py.Unicode_AsUTF8AndSize(o, &l); if (!s) { py.Err_Clear(); return str_c(""); } return str_new(s, (size_t)l); }
    if (py.TBytes && py_is(o, py.TBytes) && py.Bytes_AsStringAndSize) {
        char *b;
        Py_ssize_t_ l;
        if (py.Bytes_AsStringAndSize(o, &b, &l) == 0) return bytes_new(str_new(b, (size_t)l));
        py.Err_Clear();
    }
    if (py_is_exact(o, py.TList) || py_is_exact(o, py.TTuple)) {
        int is_list = py_is_exact(o, py.TList);
        Py_ssize_t_ n = is_list ? py.List_Size(o) : py.Tuple_Size(o), i;
        Value out = is_list ? list_new(n) : tuple_new(n);
        for (i = 0; i < n; i++) {
            PyObj *it = is_list ? py.List_GetItem(o, i) : py.Tuple_GetItem(o, i);   /* borrowed */
            Value x = py_to_wk(T, it, depth + 1);
            if (is_list) list_push(out, x); else AS_TUPLE(out)->items[i] = x;
        }
        return out;
    }
    if (py_is_exact(o, py.TDict)) {
        Value m = map_new();
        Py_ssize_t_ pos = 0;
        PyObj *k, *v;
        while (py.Dict_Next(o, &pos, &k, &v)) {
            Value kk = py_to_wk(T, k, depth + 1), vv = py_to_wk(T, v, depth + 1);
            int ok;
            value_hash(kk, &ok);
            if (!ok) kk = to_str(T, kk);
            map_set(T, m, kk, vv);
        }
        return m;
    }
    py.IncRef(o);
    return py_wrap(o);
}

static PyObj *wk_to_py(Ctx *T, Value v, int depth) {
    if (depth > 40) { py.IncRef(py.None); return py.None; }
    switch (v.t) {
    case T_NONE: py.IncRef(py.None); return py.None;
    case T_BOOL: return py.Bool_FromLong((long)v.u.i);
    case T_INT: return py.Long_FromLongLong((long long)v.u.i);
    case T_FLOAT: return py.Float_FromDouble(v.u.f);
    case T_STR: return py.Unicode_FromStringAndSize(AS_STR(v)->data, (Py_ssize_t_)AS_STR(v)->len);
    case T_SOME: case T_OK: case T_ERR: return wk_to_py(T, AS_BOX(v)->v, depth + 1);
    case T_LIST: case T_RANGE: case T_TENSOR: {
        Value l = iter_to_list(T, v);
        PyObj *o;
        int64_t i;
        if (T->sig) { T->sig = SIG_NONE; py.IncRef(py.None); return py.None; }
        if (v.t == T_TENSOR && AS_TENSOR(v)->ndim > 1) {
            /* nested lists for matrices */
            o = py.List_New((Py_ssize_t_)AS_LIST(l)->len);
            for (i = 0; i < AS_LIST(l)->len; i++) py.List_SetItem(o, (Py_ssize_t_)i, wk_to_py(T, AS_LIST(l)->items[i], depth + 1));
            return o;
        }
        o = py.List_New((Py_ssize_t_)AS_LIST(l)->len);
        for (i = 0; i < AS_LIST(l)->len; i++) py.List_SetItem(o, (Py_ssize_t_)i, wk_to_py(T, AS_LIST(l)->items[i], depth + 1));
        return o;
    }
    case T_TUPLE: {
        PyObj *o = py.Tuple_New((Py_ssize_t_)AS_TUPLE(v)->len);
        int64_t i;
        for (i = 0; i < AS_TUPLE(v)->len; i++) py.Tuple_SetItem(o, (Py_ssize_t_)i, wk_to_py(T, AS_TUPLE(v)->items[i], depth + 1));
        return o;
    }
    case T_MAP: {
        PyObj *d = py.Dict_New();
        Value k, x;
        int64_t pos = 0;
        while (map_iter(v, &pos, &k, &x)) {
            PyObj *pk = wk_to_py(T, k, depth + 1), *px = wk_to_py(T, x, depth + 1);
            py.Dict_SetItem(d, pk, px);
            py.DecRef(pk); py.DecRef(px);
        }
        return d;
    }
    case T_INST: {
        PyObj *d = py.Dict_New();
        Inst *in = AS_INST(v);
        int i;
        for (i = 0; i < in->n; i++) {
            PyObj *px = wk_to_py(T, in->fields[i].v, depth + 1);
            py.Dict_SetItemString(d, in->fields[i].name->name, px);
            py.DecRef(px);
        }
        return d;
    }
    case T_NATIVE:
        if (IS_PY(v)) { py.IncRef(PYO(v)); return PYO(v); }
        if (AS_NATIVE(v)->type == &BYTES_T && py.Bytes_FromStringAndSize) {
            Str *bs = AS_STR(AS_NATIVE(v)->data);
            return py.Bytes_FromStringAndSize(bs->data, (Py_ssize_t_)bs->len);
        }
        break;
    default: break;
    }
    {
        Value s = to_str(T, v);
        return py.Unicode_FromStringAndSize(AS_STR(s)->data, (Py_ssize_t_)AS_STR(s)->len);
    }
}

static void pyobj_tostr(Ctx *T, Value self, SB *sb) {
    int g;
    PyObj *s;
    (void)T;
    if (!py.ok) { sb_puts(sb, "<pyobject>"); return; }
    g = py.GILState_Ensure();
    s = py.Str(PYO(self));
    if (s) { Py_ssize_t_ l; const char *c = py.Unicode_AsUTF8AndSize(s, &l); if (c) sb_put(sb, c, (size_t)l); py.DecRef(s); }
    else { py.Err_Clear(); sb_puts(sb, "<pyobject>"); }
    py.GILState_Release(g);
}

static Value py_getattr_v(Ctx *T, Value obj, const char *name) {
    int g = py.GILState_Ensure();
    PyObj *r = py.GetAttrString(PYO(obj), name);
    Value v;
    if (!r) { v = py_error(T, name); py.GILState_Release(g); return v; }
    v = py_take(T, r);
    py.GILState_Release(g);
    return v;
}

static Value py_call_v(Ctx *T, PyObj *fn, Args *a, const char *what) {
    PyObj *args, *kw = NULL, *r;
    Value v;
    int i, g = py.GILState_Ensure();
    args = py.Tuple_New(a->argc);
    for (i = 0; i < a->argc; i++) py.Tuple_SetItem(args, i, wk_to_py(T, a->argv[i], 0));
    if (a->nkw) {
        kw = py.Dict_New();
        for (i = 0; i < a->nkw; i++) { PyObj *x = wk_to_py(T, a->kwv[i], 0); py.Dict_SetItemString(kw, a->kwn[i]->name, x); py.DecRef(x); }
    }
    r = py.Call(fn, args, kw);
    py.DecRef(args);
    if (kw) py.DecRef(kw);
    if (!r) { v = py_error(T, what); py.GILState_Release(g); return v; }
    v = py_take(T, r);
    py.GILState_Release(g);
    return v;
}

Value ffi_python_import(Ctx *T, const char *name) {
    int g;
    PyObj *m;
    Value v;
    if (!py_load()) return rt_error_kind(T, "ffi", "Python interop is unavailable: %s", py.err);
    g = py.GILState_Ensure();
    m = py.Import_ImportModule(name);
    if (!m) {
        v = py_error(T, "import");
        py.GILState_Release(g);
        {
            SB sb;
            Value m2;
            sb_init(&sb);
            sb_puts(&sb, cstr(T->errmsg));
            sb_printf(&sb, " (tip: pip install %s)", name);
            m2 = str_from_sb(&sb);
            T->errmsg = m2;
        }
        return v;
    }
    v = py_wrap(m);
    py.GILState_Release(g);
    return v;
}

static char *dedent(const char *code) {
    const char *p = code;
    int minind = 1 << 30;
    SB sb;
    while (*p) {
        const char *ls = p;
        int ind = 0;
        while (*p == ' ' || *p == '\t') { ind++; p++; }
        if (*p && *p != '\n' && *p != '\r' && *p != '#' && ind < minind) minind = ind;
        while (*p && *p != '\n') p++;
        if (*p) p++;
        (void)ls;
    }
    if (minind == 1 << 30) minind = 0;
    sb_init(&sb);
    p = code;
    while (*p) {
        int k = 0;
        while (k < minind && (*p == ' ' || *p == '\t')) { k++; p++; }
        while (*p && *p != '\n') sb_putc(&sb, *p++);
        if (*p) sb_putc(&sb, *p++);
    }
    return sb_take(&sb);
}

int ffi_pyblock(Ctx *T, const char *code, Env *env) {
    int g;
    PyObj *glob, *r, *k, *v;
    Py_ssize_t_ pos = 0;
    char *src;
    Env *e;
    if (!py_load()) { rt_error_kind(T, "ffi", "pyblock needs Python: %s", py.err); return -1; }
    src = dedent(code);
    g = py.GILState_Ensure();
    glob = py.Dict_New();
    py.Dict_SetItemString(glob, "__builtins__", py.builtins);
    for (e = env; e && e != T->I->builtins; e = e->parent) {
        int i;
        for (i = 0; i < e->n; i++) {
            Value x = e->slots[i].v;
            PyObj *px;
            if (x.t == T_FUNC || x.t == T_BUILTIN || x.t == T_BOUND || x.t == T_CLASS || x.t == T_MODULE) continue;
            {
                PyObj *ks = py.Unicode_FromStringAndSize(e->slots[i].name->name, (Py_ssize_t_)e->slots[i].name->len);
                PyObj *exist = NULL;
                (void)exist;
                px = wk_to_py(T, x, 0);
                if (!py.GetItem || 1) py.Dict_SetItem(glob, ks, px);
                py.DecRef(ks);
                py.DecRef(px);
            }
        }
    }
    r = py.Run_String(src, 257, glob, glob);
    free(src);
    if (!r) { py_error(T, "pyblock"); py.DecRef(glob); py.GILState_Release(g); return -1; }
    py.DecRef(r);
    while (py.Dict_Next(glob, &pos, &k, &v)) {
        Py_ssize_t_ l;
        const char *name = py.Unicode_AsUTF8AndSize(k, &l);
        if (!name || (name[0] == '_' && name[1] == '_')) continue;
        env_define(env, sym_intern(name, (size_t)l), py_to_wk(T, v, 0), 0);
    }
    py.DecRef(glob);
    py.GILState_Release(g);
    return 0;
}

static int py_op_index(int op) {
    switch (op) {
    case TK_PLUS: return 0; case TK_MINUS: return 1; case TK_STAR: return 2; case TK_SLASH: return 3;
    case TK_PERCENT: return 4; default: return -1;
    }
}
static int py_cmp_op(int op) {
    switch (op) { case TK_LT: return 0; case TK_LTEQ: return 1; case TK_EQEQ: return 2; case TK_BANGEQ: return 3; case TK_GT: return 4; case TK_GTEQ: return 5; default: return -1; }
}

/* ═══════════════════════════ Node.js bridge ═══════════════════════════ */
static const char *JS_BRIDGE =
    "const rl=require('readline').createInterface({input:process.stdin,terminal:false});"
    "const mods={};"
    "rl.on('line',line=>{let res;try{const r=JSON.parse(line);"
    "if(r.action==='require'){mods[r.id]=require(r.path);res={ok:true};}"
    "else if(r.action==='call'){const m=mods[r.id];const fn=r.method?m[r.method]:m;"
    "if(typeof fn!=='function')throw new Error(r.method+' is not a function');"
    "const result=fn.apply(m,r.args);res={ok:true,result:result===undefined?null:result};}"
    "else if(r.action==='get'){const v=r.method?mods[r.id][r.method]:mods[r.id];res={ok:true,result:(typeof v==='function')?{__fn__:true}:(v===undefined?null:v)};}"
    "else if(r.action==='store'){mods[r.new_id]=mods[r.src_id][r.prop];res={ok:true};}"
    "}catch(e){res={ok:false,error:e.message};}"
    "process.stdout.write(JSON.stringify(res)+'\\n');});";
static plat_child *js_child;
static int js_counter;

static Value js_send(Ctx *T, Value req) {
    SB sb;
    char *line;
    size_t len;
    Value res;
    if (!js_child) {
        char *node = plat_which("node");
        const char *argv[4];
        if (!node) return rt_error_kind(T, "ffi", "Node.js not found on PATH; install Node.js to use 'import js'");
        argv[0] = node; argv[1] = "-e"; argv[2] = JS_BRIDGE; argv[3] = NULL;
        js_child = plat_child_spawn(argv, 1);
        free(node);
        if (!js_child) return rt_error_kind(T, "ffi", "could not start node");
    }
    sb_init(&sb);
    json_write(T, req, &sb, -1, 0, 0);
    CHECK(T);
    sb_putc(&sb, '\n');
    plat_child_write(js_child, sb.buf, sb.len);
    sb_free(&sb);
    BLOCKING_BEGIN(T);
    line = plat_child_readline(js_child, 120, &len);
    BLOCKING_END(T);
    if (!line) return rt_error_kind(T, "ffi", "the Node.js bridge stopped responding");
    res = json_parse(T, line, len);
    free(line);
    CHECK(T);
    if (!truthy(map_get_c(res, "ok"))) return rt_error_kind(T, "ffi", "JS error: %s", cstr(map_get_c(res, "error")));
    return map_get_c(res, "result");
}

static Value js_getattr(Ctx *T, Value self, Sym *name, int *found);
static void js_tostr(Ctx *T, Value self, SB *sb) { (void)T; sb_printf(sb, "<js %s>", cstr(AS_NATIVE(self)->extra)); }
static const NativeType JS_T = { "jsobject", js_getattr, NULL, js_tostr };
/* data: module id; extra: method name (or none for module) */
static Value js_new(Value id, Value method) { Value v = native_new(&JS_T, NULL); AS_NATIVE(v)->data = id; AS_NATIVE(v)->extra = method; return v; }
static Value js_getattr(Ctx *T, Value self, Sym *name, int *found) {
    *found = 1;
    if (AS_NATIVE(self)->extra.t == T_STR) {
        /* chained: store sub-object first */
        Value req = map_new(), nid = str_fmt("m%d", ++js_counter);
        map_set_c(req, "action", str_c("store"));
        map_set_c(req, "src_id", AS_NATIVE(self)->data);
        map_set_c(req, "prop", AS_NATIVE(self)->extra);
        map_set_c(req, "new_id", nid);
        js_send(T, req);
        CHECK(T);
        return js_new(nid, name->str);
    }
    return js_new(AS_NATIVE(self)->data, name->str);
}
static Value js_call(Ctx *T, Value self, Args *a) {
    Value req = map_new(), args = list_from(a->argv, a->argc);
    map_set_c(req, "action", str_c("call"));
    map_set_c(req, "id", AS_NATIVE(self)->data);
    map_set_c(req, "method", AS_NATIVE(self)->extra);
    map_set_c(req, "args", args);
    return js_send(T, req);
}
static Value js_import(Ctx *T, const char *path) {
    Value req = map_new(), id = str_fmt("m%d", ++js_counter);
    map_set_c(req, "action", str_c("require"));
    map_set_c(req, "id", id);
    map_set_c(req, "path", str_c(path));
    js_send(T, req);
    CHECK(T);
    return js_new(id, v_none());
}

/* ═══════════════════════════ C libraries ══════════════════════════════ */
typedef struct CLib { void *h; } CLib;
static Value clib_getattr(Ctx *T, Value self, Sym *name, int *found);
static void clib_tostr(Ctx *T, Value self, SB *sb) { (void)T; sb_printf(sb, "<c library %s>", cstr(AS_NATIVE(self)->data)); }
static const NativeType CLIB_T = { "clib", clib_getattr, NULL, clib_tostr };
static const NativeType CFN_T = { "cfunction", NULL, NULL, NULL };
typedef double (*dfn0)(void);
typedef double (*dfn1)(double);
typedef double (*dfn2)(double, double);
typedef double (*dfn3)(double, double, double);
typedef double (*dfn4)(double, double, double, double);
typedef double (*dfn5)(double, double, double, double, double);
typedef double (*dfn6)(double, double, double, double, double, double);
typedef intptr_t (*ifn0)(void);
typedef intptr_t (*ifn1)(intptr_t);
typedef intptr_t (*ifn2)(intptr_t, intptr_t);
typedef intptr_t (*ifn3)(intptr_t, intptr_t, intptr_t);
typedef intptr_t (*ifn4)(intptr_t, intptr_t, intptr_t, intptr_t);
static Value clib_getattr(Ctx *T, Value self, Sym *name, int *found) {
    void *fp = plat_dlsym(((CLib *)AS_NATIVE(self)->ptr)->h, name->name);
    Value v;
    (void)T;
    if (!fp) { *found = 0; return NONEV; }
    *found = 1;
    v = native_new(&CFN_T, fp);
    AS_NATIVE(v)->data = name->str;
    return v;
}
static Value cfn_call(Ctx *T, Value fnv, Args *a) {
    void *fp = AS_NATIVE(fnv)->ptr;
    int i, any_str = 0;
    double d[6];
    intptr_t p[6];
    if (a->argc > 6) return rt_error_kind(T, "ffi", "C calls support at most 6 arguments");
    for (i = 0; i < a->argc; i++) {
        Value x = a->argv[i];
        if (x.t == T_STR) { any_str = 1; p[i] = (intptr_t)AS_STR(x)->data; }
        else if (IS_NUM(x)) { d[i] = num_f(x); p[i] = (intptr_t)num_i(x); }
        else return rt_error_kind(T, "ffi", "C call argument %d must be a number or string", i + 1);
    }
    if (any_str) {
        intptr_t r;
        for (i = 0; i < a->argc; i++) if (a->argv[i].t == T_FLOAT) return rt_error_kind(T, "ffi", "cannot mix float and string arguments in a C call");
        switch (a->argc) {
        case 0: r = ((ifn0)fp)(); break; case 1: r = ((ifn1)fp)(p[0]); break; case 2: r = ((ifn2)fp)(p[0], p[1]); break;
        case 3: r = ((ifn3)fp)(p[0], p[1], p[2]); break; default: r = ((ifn4)fp)(p[0], p[1], p[2], p[3]); break;
        }
        return v_int((int64_t)(int)r);
    }
    switch (a->argc) {
    case 0: return v_float(((dfn0)fp)());
    case 1: return v_float(((dfn1)fp)(d[0]));
    case 2: return v_float(((dfn2)fp)(d[0], d[1]));
    case 3: return v_float(((dfn3)fp)(d[0], d[1], d[2]));
    case 4: return v_float(((dfn4)fp)(d[0], d[1], d[2], d[3]));
    case 5: return v_float(((dfn5)fp)(d[0], d[1], d[2], d[3], d[4]));
    default: return v_float(((dfn6)fp)(d[0], d[1], d[2], d[3], d[4], d[5]));
    }
}
static Value c_import(Ctx *T, const char *name) {
    char buf[1024];
    void *h = NULL;
    const char *base = name;
    CLib *cl;
    Value v;
    if (!strncmp(base, "lib", 3)) base += 3;
    h = plat_dlopen(name);
#ifdef _WIN32
    if (!h) { snprintf(buf, sizeof buf, "%s.dll", name); h = plat_dlopen(buf); }
    if (!h && (!strcmp(base, "m") || !strcmp(base, "c"))) h = plat_dlopen("ucrtbase.dll");
#elif defined(__APPLE__)
    if (!h) { snprintf(buf, sizeof buf, "lib%s.dylib", base); h = plat_dlopen(buf); }
    if (!h && (!strcmp(base, "m") || !strcmp(base, "c"))) h = plat_dlopen("/usr/lib/libSystem.B.dylib");
#else
    if (!h) { snprintf(buf, sizeof buf, "lib%s.so", base); h = plat_dlopen(buf); }
    if (!h) { snprintf(buf, sizeof buf, "lib%s.so.6", base); h = plat_dlopen(buf); }
    if (!h) { snprintf(buf, sizeof buf, "lib%s.so.1", base); h = plat_dlopen(buf); }
#endif
    if (!h) return rt_error_kind(T, "ffi", "C library not found: '%s'. Pass the filename directly (e.g. './libfoo.so') or install it.", name);
    cl = (CLib *)calloc(1, sizeof *cl);
    cl->h = h;
    v = native_new(&CLIB_T, cl);
    AS_NATIVE(v)->data = str_c(name);
    return v;
}

/* ═══════════════════════════ Java / Swift (toolchain) ═════════════════ */
static int valid_ident_path(const char *s) {
    if (!*s || !(isalpha((unsigned char)*s) || *s == '_')) return 0;
    for (; *s; s++) if (!(isalnum((unsigned char)*s) || *s == '_' || *s == '.')) return 0;
    return 1;
}
static void lit_escape(SB *sb, const char *s) {
    sb_putc(sb, '"');
    for (; *s; s++) { if (*s == '\\') sb_puts(sb, "\\\\"); else if (*s == '"') sb_puts(sb, "\\\""); else if (*s == '\n') sb_puts(sb, "\\n"); else sb_putc(sb, *s); }
    sb_putc(sb, '"');
}
static void arg_literal(Ctx *T, SB *sb, Value v) {
    if (v.t == T_BOOL) sb_puts(sb, v.u.i ? "true" : "false");
    else if (v.t == T_INT || v.t == T_FLOAT) value_str(T, v, sb);
    else if (v.t == T_STR) lit_escape(sb, AS_STR(v)->data);
    else if (v.t == T_LIST) {
        int64_t i;
        sb_putc(sb, '[');
        for (i = 0; i < AS_LIST(v)->len; i++) { if (i) sb_puts(sb, ", "); arg_literal(T, sb, AS_LIST(v)->items[i]); }
        sb_putc(sb, ']');
    } else { Value s = to_str(T, v); lit_escape(sb, AS_STR(s)->data); }
}
static Value parse_scalar_out(const char *s, size_t n) {
    extern int wk_parse_int(const char *, int64_t *, int);
    extern int wk_parse_float(const char *, double *);
    char *t = wk_strndup(s, n);
    int64_t i;
    double d;
    Value r;
    size_t e = n;
    while (e && (t[e - 1] == '\n' || t[e - 1] == '\r' || t[e - 1] == ' ')) t[--e] = 0;
    if (wk_parse_int(t, &i, 10) == 0) r = v_int(i);
    else if (wk_parse_float(t, &d) == 0) r = v_float(d);
    else r = str_c(t);
    free(t);
    return r;
}
static const NativeType JAVA_T = { "javaclass", NULL, NULL, NULL };
static const NativeType JAVAFN_T = { "javamethod", NULL, NULL, NULL };
static const NativeType SWIFT_T = { "swiftmodule", NULL, NULL, NULL };
static const NativeType SWIFTFN_T = { "swiftfunction", NULL, NULL, NULL };
static Value java_call(Ctx *T, const char *cls, const char *method, Args *a) {
    char *javac = plat_which("javac"), *java = plat_which("java"), *tmp;
    SB src, dir, srcp;
    const char *short_name = strrchr(cls, '.') ? strrchr(cls, '.') + 1 : cls;
    plat_proc_result r;
    const char *argv[6];
    int i;
    unsigned int rnd;
    Value out;
    if (!javac || !java) { free(javac); free(java); return rt_error_kind(T, "ffi", "Java not found; install a JDK (javac and java on PATH) to use 'import java'"); }
    if (!valid_ident_path(cls) || !valid_ident_path(method)) { free(javac); free(java); return rt_error_kind(T, "ffi", "invalid Java class or method name"); }
    sb_init(&src);
    sb_printf(&src, "import %s;\npublic class _WakaJava { public static void main(String[] a) { System.out.println(%s.%s(", cls, short_name, method);
    for (i = 0; i < a->argc; i++) { if (i) sb_puts(&src, ", "); arg_literal(T, &src, a->argv[i]); }
    sb_puts(&src, ")); } }\n");
    tmp = plat_temp_dir();
    plat_random_bytes(&rnd, sizeof rnd);
    sb_init(&dir);
    sb_printf(&dir, "%s%cwaka-java-%u", tmp, PLAT_SEP, rnd);
    free(tmp);
    plat_mkdirs(dir.buf);
    sb_init(&srcp);
    sb_printf(&srcp, "%s%c_WakaJava.java", dir.buf, PLAT_SEP);
    plat_write_file(srcp.buf, src.buf, src.len, 0);
    BLOCKING_BEGIN(T);
    argv[0] = javac; argv[1] = srcp.buf; argv[2] = NULL;
    plat_run(argv, NULL, NULL, 0, 120, 0, 0, &r);
    BLOCKING_END(T);
    if (r.status != 0) { out = rt_error_kind(T, "ffi", "Java compile error: %.400s", r.err); plat_proc_result_free(&r); goto done; }
    plat_proc_result_free(&r);
    BLOCKING_BEGIN(T);
    argv[0] = java; argv[1] = "-cp"; argv[2] = dir.buf; argv[3] = "_WakaJava"; argv[4] = NULL;
    plat_run(argv, NULL, NULL, 0, 120, 0, 0, &r);
    BLOCKING_END(T);
    if (r.status != 0) out = rt_error_kind(T, "ffi", "Java runtime error: %.400s", r.err);
    else out = parse_scalar_out(r.out, r.outlen);
    plat_proc_result_free(&r);
done:
    {
        SB cls_p;
        sb_init(&cls_p);
        sb_printf(&cls_p, "%s%c_WakaJava.class", dir.buf, PLAT_SEP);
        plat_remove(cls_p.buf);
        plat_remove(srcp.buf);
        plat_remove(dir.buf);
        sb_free(&cls_p);
    }
    sb_free(&src); sb_free(&dir); sb_free(&srcp);
    free(javac); free(java);
    return out;
}
static Value swift_call(Ctx *T, const char *mod, const char *fn, Args *a) {
    char *swift = plat_which("swift");
    SB src;
    const char *argv[3];
    plat_proc_result r;
    int i;
    Value out;
    if (!swift) return rt_error_kind(T, "ffi", "Swift not found; install the Swift toolchain to use 'import swift'");
    if (!valid_ident_path(mod) || !valid_ident_path(fn)) { free(swift); return rt_error_kind(T, "ffi", "invalid Swift module or function name"); }
    sb_init(&src);
    sb_printf(&src, "import %s\nlet result = %s(", mod, fn);
    for (i = 0; i < a->argc; i++) { if (i) sb_puts(&src, ", "); arg_literal(T, &src, a->argv[i]); }
    sb_puts(&src, ")\nprint(result)\n");
    argv[0] = swift; argv[1] = "-"; argv[2] = NULL;
    BLOCKING_BEGIN(T);
    plat_run(argv, NULL, src.buf, src.len, 120, 0, 0, &r);
    BLOCKING_END(T);
    if (r.status != 0) out = rt_error_kind(T, "ffi", "Swift error in %s.%s: %.400s", mod, fn, r.err);
    else out = parse_scalar_out(r.out, r.outlen);
    plat_proc_result_free(&r);
    sb_free(&src);
    free(swift);
    return out;
}

/* ═══════════════════════════ import dispatch ══════════════════════════ */
Value ffi_import(Ctx *T, const char *lang, const char *path) {
    if (!strcmp(lang, "python")) return ffi_python_import(T, path);
    if (!strcmp(lang, "js")) return js_import(T, path);
    if (!strcmp(lang, "c") || !strcmp(lang, "cpp")) return c_import(T, path);
    if (!strcmp(lang, "java")) {
        Value v;
        if (!valid_ident_path(path)) return rt_error_kind(T, "ffi", "invalid Java class name '%s'", path);
        v = native_new(&JAVA_T, NULL);
        AS_NATIVE(v)->data = str_c(path);
        return v;
    }
    if (!strcmp(lang, "swift")) {
        Value v;
        char *s = plat_which("swift");
        if (!s) return rt_error_kind(T, "ffi", "Swift not found; install the Swift toolchain to use 'import swift'");
        free(s);
        v = native_new(&SWIFT_T, NULL);
        AS_NATIVE(v)->data = str_c(path);
        return v;
    }
    return rt_error_kind(T, "ffi", "unknown import language '%s'", lang);
}

/* ═══════════════════════════ generic hooks ════════════════════════════ */
Value ffi_getattr(Ctx *T, Value obj, Sym *name, int *handled) {
    *handled = 0;
    if (IS_PY(obj)) { *handled = 1; if (policy_check(T, "ffi", "python") < 0) return NONEV; return py_getattr_v(T, obj, name->name); }
    if (obj.t == T_NATIVE && (AS_NATIVE(obj)->type == &JAVA_T || AS_NATIVE(obj)->type == &SWIFT_T)) {
        Value v = native_new(AS_NATIVE(obj)->type == &JAVA_T ? &JAVAFN_T : &SWIFTFN_T, NULL);
        AS_NATIVE(v)->data = AS_NATIVE(obj)->data;
        AS_NATIVE(v)->extra = name->str;
        *handled = 1;
        return v;
    }
    return NONEV;
}
int ffi_setattr(Ctx *T, Value obj, Sym *name, Value v) {
    if (IS_PY(obj)) {
        int g = py.GILState_Ensure(), rc;
        PyObj *pv = wk_to_py(T, v, 0);
        rc = py.SetAttrString(PYO(obj), name->name, pv);
        py.DecRef(pv);
        if (rc != 0) py_error(T, name->name);
        py.GILState_Release(g);
        return rc == 0 ? 0 : -1;
    }
    return -1;
}
Value ffi_call(Ctx *T, Value fn, Args *a, int *handled) {
    *handled = 0;
    if (fn.t != T_NATIVE) return NONEV;
    if (IS_PY(fn)) { *handled = 1; if (policy_check(T, "ffi", "python") < 0) return NONEV; return py_call_v(T, PYO(fn), a, "call"); }
    if (AS_NATIVE(fn)->type == &JS_T) { *handled = 1; return js_call(T, fn, a); }
    if (AS_NATIVE(fn)->type == &CFN_T) { *handled = 1; return cfn_call(T, fn, a); }
    if (AS_NATIVE(fn)->type == &JAVAFN_T) { *handled = 1; return java_call(T, cstr(AS_NATIVE(fn)->data), cstr(AS_NATIVE(fn)->extra), a); }
    if (AS_NATIVE(fn)->type == &SWIFTFN_T) { *handled = 1; return swift_call(T, cstr(AS_NATIVE(fn)->data), cstr(AS_NATIVE(fn)->extra), a); }
    return regex_call(T, fn, a, handled);
}
Value ffi_index(Ctx *T, Value obj, Value idx, int *handled) {
    *handled = 0;
    if (IS_PY(obj)) {
        int g = py.GILState_Ensure();
        PyObj *k = wk_to_py(T, idx, 0), *r = py.GetItem(PYO(obj), k);
        Value v;
        *handled = 1;
        py.DecRef(k);
        v = r ? py_take(T, r) : py_error(T, "index");
        py.GILState_Release(g);
        return v;
    }
    return df_index(T, obj, idx, handled);
}
int ffi_setindex(Ctx *T, Value obj, Value idx, Value v) {
    if (IS_PY(obj)) {
        int g = py.GILState_Ensure(), rc;
        PyObj *k = wk_to_py(T, idx, 0), *pv = wk_to_py(T, v, 0);
        rc = py.SetItem(PYO(obj), k, pv);
        py.DecRef(k); py.DecRef(pv);
        if (rc != 0) py_error(T, "index assignment");
        py.GILState_Release(g);
        return rc == 0 ? 0 : -1;
    }
    return -1;
}
Value ffi_binop(Ctx *T, int op, Value a, Value b, int *handled) {
    *handled = 0;
    if (IS_PY(a) || IS_PY(b)) {
        int g, oi = py_op_index(op), ci = py_cmp_op(op);
        PyObj *x, *y, *r = NULL;
        Value v;
        if (oi < 0 && ci < 0 && op != TK_STARSTAR) return NONEV;
        *handled = 1;
        g = py.GILState_Ensure();
        x = wk_to_py(T, a, 0);
        y = wk_to_py(T, b, 0);
        if (op == TK_STARSTAR) r = py.Power(x, y, py.None);
        else if (oi >= 0) r = py.Num[oi](x, y);
        else r = py.RichCompare(x, y, ci);
        py.DecRef(x); py.DecRef(y);
        v = r ? py_take(T, r) : py_error(T, tok_op_str(op));
        py.GILState_Release(g);
        return v;
    }
    return NONEV;
}
Value ffi_iter_list(Ctx *T, Value obj, int *handled) {
    Value r;
    *handled = 0;
    if (IS_PY(obj)) {
        int g = py.GILState_Ensure();
        PyObj *it = py.GetIter(PYO(obj)), *x;
        Value out = list_new(8);
        *handled = 1;
        if (!it) { Value e = py_error(T, "iteration"); py.GILState_Release(g); return e; }
        while ((x = py.Iter_Next(it)) != NULL) list_push(out, py_take(T, x));
        py.DecRef(it);
        if (py.Err_Occurred()) { Value e = py_error(T, "iteration"); py.GILState_Release(g); return e; }
        py.GILState_Release(g);
        return out;
    }
    r = pipeline_iter_list(T, obj, handled);
    if (*handled) return r;
    r = df_iter_list(T, obj, handled);
    if (*handled) return r;
    return file_handle_lines(T, obj, handled);
}

/* ═══════════════════════════ py / jvm / node modules ══════════════════ */
FN(py_available) { (void)T; (void)self; (void)a; return v_bool(py_load()); }
FN(py_import_fn) { (void)self; if (policy_check(T, "ffi", "python") < 0) return NONEV; return ffi_python_import(T, arg_str(T, a, 0, "name", "")); }
FN(py_eval) {
    int g;
    PyObj *glob, *r;
    Value v;
    (void)self;
    if (policy_check(T, "ffi", "python") < 0) return NONEV;
    if (!py_load()) return rt_error_kind(T, "ffi", "Python interop is unavailable: %s", py.err);
    g = py.GILState_Ensure();
    glob = py.Dict_New();
    py.Dict_SetItemString(glob, "__builtins__", py.builtins);
    r = py.Run_String(arg_str(T, a, 0, "expr", ""), 258 /* Py_eval_input */, glob, glob);
    v = r ? py_take(T, r) : py_error(T, "eval");
    py.DecRef(glob);
    py.GILState_Release(g);
    return v;
}
FN(py_exec) {
    (void)self;
    if (policy_check(T, "ffi", "python") < 0) return NONEV;
    ffi_pyblock(T, arg_str(T, a, 0, "code", ""), env_new(T->I->globals));
    return NONEV;
}
FN(py_call) {
    Value m = A0, fn;
    Args b = *a;
    (void)self;
    if (policy_check(T, "ffi", "python") < 0) return NONEV;
    if (m.t == T_STR) { m = ffi_python_import(T, AS_STR(m)->data); CHECK(T); }
    fn = get_attr(T, m, sym_c(arg_str(T, a, 1, "method", "")));
    CHECK(T);
    b.argc = a->argc > 2 ? a->argc - 2 : 0;
    b.argv = a->argv + 2;
    return call_value(T, fn, &b);
}
FN(jvm_available) { char *j = plat_which("java"), *c = plat_which("javac"); int ok = j && c; (void)T; (void)self; (void)a; free(j); free(c); return v_bool(ok); }
FN(jvm_import) { (void)self; if (policy_check(T, "ffi", "java") < 0) return NONEV; return ffi_import(T, "java", arg_str(T, a, 0, "class", "")); }
FN(jvm_call) {
    Args b = *a;
    Value cls = A0;
    (void)self;
    if (policy_check(T, "ffi", "java") < 0) return NONEV;
    b.argc = a->argc > 2 ? a->argc - 2 : 0;
    b.argv = a->argv + 2;
    return java_call(T, cls.t == T_NATIVE ? cstr(AS_NATIVE(cls)->data) : cstr(to_str(T, cls)), arg_str(T, a, 1, "method", ""), &b);
}
FN(node_available) { char *n = plat_which("node"); (void)T; (void)self; (void)a; free(n); return v_bool(n != NULL); }
FN(node_require) { (void)self; if (policy_check(T, "ffi", "node") < 0) return NONEV; return js_import(T, arg_str(T, a, 0, "name", "")); }
FN(node_eval) {
    char *node = plat_which("node");
    const char *argv[4];
    plat_proc_result r;
    SB code;
    Value out;
    (void)self;
    if (policy_check(T, "ffi", "node") < 0) { free(node); return NONEV; }
    if (!node) return rt_error_kind(T, "ffi", "Node.js not found on PATH");
    sb_init(&code);
    sb_puts(&code, "process.stdout.write(String(eval(require('fs').readFileSync(0,'utf8'))))");
    argv[0] = node; argv[1] = "-e"; argv[2] = code.buf; argv[3] = NULL;
    {
        const char *expr = arg_str(T, a, 0, "expr", "");
        BLOCKING_BEGIN(T);
        plat_run(argv, NULL, expr, strlen(expr), 60, 0, 0, &r);
        BLOCKING_END(T);
    }
    if (r.status != 0) out = rt_error_kind(T, "ffi", "node: %.400s", r.err);
    else out = str_new(r.out, r.outlen);
    plat_proc_result_free(&r);
    sb_free(&code);
    free(node);
    return out;
}

FN(node_call) {
    Value m = A0, fn;
    Args b = *a;
    (void)self;
    if (policy_check(T, "ffi", "node") < 0) return NONEV;
    if (m.t == T_STR) { m = js_import(T, AS_STR(m)->data); CHECK(T); }
    fn = get_attr(T, m, sym_c(arg_str(T, a, 1, "method", "")));
    CHECK(T);
    b.argc = a->argc > 2 ? a->argc - 2 : 0;
    b.argv = a->argv + 2;
    return call_value(T, fn, &b);
}

void mod_ffi_install(Interp *I) {
    Module *p = module_new("py"), *j = module_new("jvm"), *n = module_new("node");
    module_fn(p, "available", py_available); module_fn(p, "import", py_import_fn); module_fn(p, "eval", py_eval);
    module_fn(p, "exec", py_exec); module_fn(p, "call", py_call);
    env_define(I->builtins, p->name, v_obj(T_MODULE, p), 0);
    module_fn(j, "available", jvm_available); module_fn(j, "import", jvm_import); module_fn(j, "call", jvm_call);
    env_define(I->builtins, j->name, v_obj(T_MODULE, j), 0);
    module_fn(n, "available", node_available); module_fn(n, "require", node_require); module_fn(n, "eval", node_eval); module_fn(n, "call", node_call);
    env_define(I->builtins, n->name, v_obj(T_MODULE, n), 0);
}
