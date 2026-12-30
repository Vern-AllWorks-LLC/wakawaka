/* main.c — the `waka` command-line tool. */
#include "waka.h"

#define EXIT_RUNTIME 1
#define EXIT_USAGE 2
#define EXIT_CHECK 3
#define EXIT_TIMEOUT 124

static int g_color;

static const char *BANNER =
    "  WakaWaka " WAKA_VERSION " - fast, safe, expressive; built for humans and AI agents\n";

static void usage(FILE *f) {
    fprintf(f,
        "%s\n"
        "usage: waka <command> [options]\n\n"
        "commands:\n"
        "  run <file.wk|-> [args...]   run a program (- reads the program from stdin)\n"
        "  eval <code>                 run a code snippet; prints the value of a final expression\n"
        "  check <file.wk>...          type-check and lint without running\n"
        "  fmt <file.wk>...            format source in place (--check, --stdout)\n"
        "  build <file.wk> [-o out]    make a standalone native executable\n"
        "  serve [dir] [--port N]      serve a directory; .wk files run as pages\n"
        "  repl [--jsonl]              interactive shell (--jsonl: one JSON request per line)\n"
        "  mcp                         run as an MCP server over stdio for AI agents\n"
        "  doc [topic]                 language and library reference (try: waka doc all)\n"
        "  version                     print version information\n\n"
        "options for run / eval / repl:\n"
        "  --json                 print one JSON result object (stdout, stderr, error, exit code)\n"
        "  --timeout SECONDS      stop after this much wall time (exit 124)\n"
        "  --max-memory MB        heap limit\n"
        "  --max-output BYTES     cap captured/printed output\n"
        "  --max-steps N          cap interpreter steps\n"
        "  --sandbox              deny shell, network, FFI, env and file access outside cwd\n"
        "  --allow-shell --allow-net --allow-ffi --allow-env\n"
        "  --allow-read[=PATH] --allow-write[=PATH] --allow-all\n"
        "  --seed N               seed the random number generator\n"
        "  --no-color             disable ANSI colours (also NO_COLOR=1)\n",
        BANNER);
}

/* ═══════════════════════════ options ══════════════════════════════════ */
typedef struct Opts {
    int json, check_only, to_stdout, jsonl, quiet;
    Policy pol;
    int has_seed;
    uint64_t seed;
    const char *output;
    const char *host;
    int port;
    const char *eval_code;
} Opts;

static void add_path(char ***arr, int *n, const char *p) {
    char *real = plat_realpath(p);
    *arr = (char **)realloc(*arr, sizeof(char *) * (size_t)(*n + 1));
    (*arr)[(*n)++] = real;
}

/* parse options anywhere before the first positional; returns index of first positional */
static int parse_opts(int argc, char **argv, int start, Opts *o, int stop_at_positional) {
    int i;
    for (i = start; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !strcmp(a, "-")) { if (stop_at_positional) return i; continue; }
        if (!strcmp(a, "--")) return i + 1;
        if (!strcmp(a, "--json")) o->json = 1;
        else if (!strcmp(a, "--jsonl")) o->jsonl = 1;
        else if (!strcmp(a, "--check")) o->check_only = 1;
        else if (!strcmp(a, "--stdout")) o->to_stdout = 1;
        else if (!strcmp(a, "--quiet") || !strcmp(a, "-q")) o->quiet = 1;
        else if (!strcmp(a, "--no-color")) g_color = 0;
        else if (!strcmp(a, "--sandbox")) o->pol.sandbox = 1;
        else if (!strcmp(a, "--allow-shell")) o->pol.allow_shell = 1;
        else if (!strcmp(a, "--allow-net")) o->pol.allow_net = 1;
        else if (!strcmp(a, "--allow-ffi")) o->pol.allow_ffi = 1;
        else if (!strcmp(a, "--allow-env")) o->pol.allow_env = 1;
        else if (!strcmp(a, "--allow-all")) { o->pol.allow_shell = o->pol.allow_net = o->pol.allow_ffi = o->pol.allow_env = o->pol.allow_read = o->pol.allow_write = 1; }
        else if (!strcmp(a, "--allow-read")) o->pol.allow_read = 1;
        else if (!strcmp(a, "--allow-write")) o->pol.allow_write = 1;
        else if (!strncmp(a, "--allow-read=", 13)) add_path(&o->pol.read_paths, &o->pol.nread, a + 13);
        else if (!strncmp(a, "--allow-write=", 14)) add_path(&o->pol.write_paths, &o->pol.nwrite, a + 14);
        else if ((!strcmp(a, "--timeout") || !strcmp(a, "-t")) && i + 1 < argc) o->pol.timeout = atof(argv[++i]);
        else if (!strncmp(a, "--timeout=", 10)) o->pol.timeout = atof(a + 10);
        else if (!strcmp(a, "--max-memory") && i + 1 < argc) o->pol.max_memory = (size_t)(atof(argv[++i]) * 1048576.0);
        else if (!strncmp(a, "--max-memory=", 13)) o->pol.max_memory = (size_t)(atof(a + 13) * 1048576.0);
        else if (!strcmp(a, "--max-output") && i + 1 < argc) o->pol.max_output = (size_t)atof(argv[++i]);
        else if (!strncmp(a, "--max-output=", 13)) o->pol.max_output = (size_t)atof(a + 13);
        else if (!strcmp(a, "--max-steps") && i + 1 < argc) o->pol.max_steps = (int64_t)atof(argv[++i]);
        else if (!strncmp(a, "--max-steps=", 12)) o->pol.max_steps = (int64_t)atof(a + 12);
        else if (!strcmp(a, "--seed") && i + 1 < argc) { o->has_seed = 1; o->seed = (uint64_t)strtoull(argv[++i], NULL, 10); }
        else if (!strncmp(a, "--seed=", 7)) { o->has_seed = 1; o->seed = (uint64_t)strtoull(a + 7, NULL, 10); }
        else if ((!strcmp(a, "-o") || !strcmp(a, "--output")) && i + 1 < argc) o->output = argv[++i];
        else if ((!strcmp(a, "-p") || !strcmp(a, "--port")) && i + 1 < argc) o->port = atoi(argv[++i]);
        else if (!strncmp(a, "--port=", 7)) o->port = atoi(a + 7);
        else if (!strcmp(a, "--host") && i + 1 < argc) o->host = argv[++i];
        else if (!strcmp(a, "-e") && i + 1 < argc) o->eval_code = argv[++i];
        else if (!strcmp(a, "--cwd") && i + 1 < argc) { if (plat_chdir(argv[++i]) < 0) { fprintf(stderr, "waka: cannot change directory to %s\n", argv[i]); exit(EXIT_USAGE); } }
        else if (!strcmp(a, "--traceback")) { /* accepted for compatibility */ }
        else { fprintf(stderr, "waka: unknown option '%s' (see: waka help)\n", a); exit(EXIT_USAGE); }
    }
    return i;
}

static void finalize_policy(Policy *p) {
    if (p->sandbox) {
        /* sandbox default: read and write the current directory only */
        if (!p->allow_read && !p->nread) { char *c = plat_getcwd(); add_path(&p->read_paths, &p->nread, c); free(c); }
        if (!p->allow_write && !p->nwrite) { char *c = plat_getcwd(); add_path(&p->write_paths, &p->nwrite, c); free(c); }
        p->allow_read = p->allow_write = 1;
        {
            /* temp dir is always writable for scratch files */
            char *t = plat_temp_dir();
            add_path(&p->write_paths, &p->nwrite, t);
            free(t);
        }
    }
    if (p->max_memory) gc_set_limit(p->max_memory);
    if (p->timeout > 0) p->deadline = plat_monotonic() + p->timeout;
}

/* ═══════════════════════════ embedded payload (waka build) ════════════ */
#define PAYLOAD_MAGIC "WAKAPAYLOAD1"
#if defined(__APPLE__) && !defined(WAKA_SLOT_PAYLOAD)
#define WAKA_SLOT_PAYLOAD 1
#endif
#ifdef WAKA_SLOT_PAYLOAD
#define SLOT_SIZE (1u << 20)
/* a patchable region inside the binary (appending would break code signatures on macOS) */
static volatile unsigned char payload_slot[SLOT_SIZE] = "WAKASLOT_v1_MARKER_7f3a9c";
/* Build the tags at runtime so the slot holds the only copy of them in the binary. */
static void slot_tag(char *out, int filled) {
    strcpy(out, "WAKASLOT");
    strcat(out, "_v1_");
    strcat(out, filled ? "FILLED_" : "MARKER_7f3a9c");
}
#endif

typedef struct VFile { char *name; char *data; size_t len; } VFile;
static VFile *vfiles;
static int nvfiles;
static char *embedded_main;

static const char *vfs_read(const char *path, size_t *len) {
    int i;
    for (i = 0; i < nvfiles; i++) if (!strcmp(vfiles[i].name, path)) { if (len) *len = vfiles[i].len; return vfiles[i].data; }
    return NULL;
}

static uint32_t rd32(const unsigned char *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static void wr32(SB *b, uint32_t v) { int i; for (i = 0; i < 4; i++) sb_putc(b, (char)((v >> (8 * i)) & 0xFF)); }

/* payload: [u32 nfiles] { [u32 namelen][name][u32 len][data] }* */
static int load_payload_blob(const unsigned char *p, size_t n) {
    size_t off = 4;
    uint32_t cnt, i;
    if (n < 4) return -1;
    cnt = rd32(p);
    for (i = 0; i < cnt; i++) {
        uint32_t nl, dl;
        if (off + 4 > n) return -1;
        nl = rd32(p + off); off += 4;
        if (off + nl + 4 > n) return -1;
        vfiles = (VFile *)realloc(vfiles, sizeof(VFile) * (size_t)(nvfiles + 1));
        vfiles[nvfiles].name = wk_strndup((const char *)p + off, nl); off += nl;
        dl = rd32(p + off); off += 4;
        if (off + dl > n) return -1;
        vfiles[nvfiles].data = wk_strndup((const char *)p + off, dl);
        vfiles[nvfiles].len = dl;
        off += dl;
        if (i == 0) embedded_main = vfiles[nvfiles].name;
        nvfiles++;
    }
    wk_vfs_read = vfs_read;
    return 0;
}

static int detect_payload(void) {
#ifdef WAKA_SLOT_PAYLOAD
    char filled[24];
    slot_tag(filled, 1);
    if (memcmp((const void *)payload_slot, filled, 19) == 0) {
        uint32_t len = rd32((const unsigned char *)payload_slot + 32);
        if (len + 36 <= SLOT_SIZE) return load_payload_blob((const unsigned char *)payload_slot + 36, len) == 0;
    }
    return 0;
#else
    char *exe = plat_exe_path();
    FILE *f;
    unsigned char tr[24];
    long end;
    int ok = 0;
    if (!exe) return 0;
    f = plat_fopen(exe, "rb");
    free(exe);
    if (!f) return 0;
    if (fseek(f, -24, SEEK_END) == 0 && fread(tr, 1, 24, f) == 24 && !memcmp(tr + 12, PAYLOAD_MAGIC, 12)) {
        uint64_t off = (uint64_t)rd32(tr) | ((uint64_t)rd32(tr + 4) << 32);
        uint32_t len = rd32(tr + 8);
        unsigned char *buf = (unsigned char *)malloc(len ? len : 1);
        fseek(f, 0, SEEK_END);
        end = ftell(f);
        if ((long)(off + len + 24) == end && fseek(f, (long)off, SEEK_SET) == 0 && fread(buf, 1, len, f) == len)
            ok = load_payload_blob(buf, len) == 0;
        free(buf);
    }
    fclose(f);
    return ok;
#endif
}

/* collect a program and its .wk imports (recursively) */
static void collect_imports(Node *n, char ***list, int *cnt) {
    int i;
    if (!n) return;
    if (n->kind == N_IMPORT && n->lit.t != T_STR && n->str && !(n->flags & NF_PAREN)) {
        *list = (char **)realloc(*list, sizeof(char *) * (size_t)(*cnt + 1));
        (*list)[(*cnt)++] = wk_strdup(n->str);
    }
    if (n->kind == N_IMPORT && (n->flags & NF_PAREN) && n->str) {
        /* bare `import name` may be a sibling .wk file */
        SB p;
        size_t k;
        sb_init(&p);
        for (k = 0; n->str[k]; k++) sb_putc(&p, n->str[k] == '.' ? '/' : n->str[k]);
        *list = (char **)realloc(*list, sizeof(char *) * (size_t)(*cnt + 1));
        (*list)[(*cnt)++] = sb_take(&p);
    }
    collect_imports(n->a, list, cnt); collect_imports(n->b, list, cnt);
    collect_imports(n->c, list, cnt); collect_imports(n->d, list, cnt);
    for (i = 0; i < n->l1.n; i++) collect_imports(n->l1.items[i], list, cnt);
    for (i = 0; i < n->l2.n; i++) collect_imports(n->l2.items[i], list, cnt);
    for (i = 0; i < n->l3.n; i++) collect_imports(n->l3.items[i], list, cnt);
}

static int has_vfile(const char *name) { return vfs_read(name, NULL) != NULL; }

static int bundle_file(const char *disk_path, const char *vname, int depth) {
    size_t len;
    char *src = plat_read_file(disk_path, &len);
    Diag d;
    Program *p;
    char **imps = NULL;
    int nimp = 0, i;
    if (!src) { fprintf(stderr, "waka build: cannot read %s\n", disk_path); return -1; }
    if (has_vfile(vname)) { free(src); return 0; }
    vfiles = (VFile *)realloc(vfiles, sizeof(VFile) * (size_t)(nvfiles + 1));
    vfiles[nvfiles].name = wk_strdup(vname);
    vfiles[nvfiles].data = src;
    vfiles[nvfiles].len = len;
    nvfiles++;
    p = parse_program(src, len, disk_path, 0, &d);
    if (!p) { fprintf(stderr, "%s:%d:%d: error: %s\n", disk_path, d.line, d.col, d.message); return -1; }
    if (depth > 50) return 0;
    collect_imports(p->root, &imps, &nimp);
    for (i = 0; i < nimp; i++) {
        SB dp, vp;
        const char *dir_end = path_basename(disk_path), *vdir_end = strrchr(vname, '/');
        size_t pl = strlen(imps[i]);
        sb_init(&dp); sb_init(&vp);
        sb_put(&dp, disk_path, (size_t)(dir_end - disk_path));
        sb_puts(&dp, imps[i]);
        if (!(pl > 3 && !strcmp(imps[i] + pl - 3, ".wk"))) sb_puts(&dp, ".wk");
        sb_put(&vp, vname, vdir_end ? (size_t)(vdir_end - vname + 1) : 0);
        sb_puts(&vp, imps[i]);
        if (!(pl > 3 && !strcmp(imps[i] + pl - 3, ".wk"))) sb_puts(&vp, ".wk");
        if (plat_isfile(dp.buf)) {
            /* normalise ../ and ./ in the virtual name */
            char *v = vp.buf, *outb = (char *)malloc(strlen(v) + 1), *o = outb;
            const char *s = v;
            while (*s) {
                const char *e = s;
                size_t n2;
                while (*e && *e != '/' && *e != '\\') e++;
                n2 = (size_t)(e - s);
                if (n2 == 1 && s[0] == '.') { }
                else if (n2 == 2 && s[0] == '.' && s[1] == '.') { if (o > outb) { o--; while (o > outb && o[-1] != '/') o--; } }
                else if (n2) { memcpy(o, s, n2); o += n2; *o++ = '/'; }
                s = *e ? e + 1 : e;
            }
            if (o > outb) o--;
            *o = 0;
            if (strncmp(outb, "<embedded>/", 11) != 0) {
                char *t = (char *)malloc(strlen(outb) + 12);
                sprintf(t, "<embedded>/%s", outb + (strncmp(outb, "<embedded>", 10) == 0 ? 10 : 0));
                free(outb);
                outb = t;
            }
            if (bundle_file(dp.buf, outb, depth + 1) < 0) return -1;
            free(outb);
        }
        sb_free(&dp); sb_free(&vp);
        free(imps[i]);
    }
    free(imps);
    return 0;
}

static int cmd_build(int argc, char **argv, Opts *o) {
    const char *file;
    char *exe, *data, out[4096];
    size_t elen;
    SB blob;
    int i;
    if (argc < 1) { fprintf(stderr, "usage: waka build <file.wk> [-o output]\n"); return EXIT_USAGE; }
    file = argv[0];
    if (!plat_isfile(file)) { fprintf(stderr, "waka build: file not found: %s\n", file); return EXIT_USAGE; }
    if (o->output) snprintf(out, sizeof out, "%s", o->output);
    else {
        size_t n = strlen(file);
        snprintf(out, sizeof out, "%.*s", (int)(n > 3 && !strcmp(file + n - 3, ".wk") ? n - 3 : n), file);
#ifdef _WIN32
        strncat(out, ".exe", sizeof out - strlen(out) - 1);
#endif
    }
    {
        char vname[1024];
        snprintf(vname, sizeof vname, "<embedded>/%s", path_basename(file));
        if (bundle_file(file, vname, 0) < 0) return EXIT_USAGE;
    }
    sb_init(&blob);
    wr32(&blob, (uint32_t)nvfiles);
    for (i = 0; i < nvfiles; i++) {
        wr32(&blob, (uint32_t)strlen(vfiles[i].name));
        sb_puts(&blob, vfiles[i].name);
        wr32(&blob, (uint32_t)vfiles[i].len);
        sb_put(&blob, vfiles[i].data, vfiles[i].len);
    }
    exe = plat_exe_path();
    if (!exe || !(data = plat_read_file(exe, &elen))) { fprintf(stderr, "waka build: cannot read the waka executable\n"); return EXIT_RUNTIME; }
#ifdef WAKA_SLOT_PAYLOAD
    {
        char mk[32], fk[32];
        size_t k, mlen, flen;
        char *pos = NULL;
        slot_tag(mk, 0);
        slot_tag(fk, 1);
        mlen = strlen(mk);
        flen = strlen(fk);
        for (k = 0; k + mlen <= elen; k++) {
            if (data[k] != 'W') continue;
            if (!memcmp(data + k, mk, mlen) || !memcmp(data + k, fk, flen)) { pos = data + k; break; }
        }
        if (!pos) { fprintf(stderr, "waka build: this waka binary has no payload slot\n"); return EXIT_RUNTIME; }
        if (blob.len + 36 > SLOT_SIZE) { fprintf(stderr, "waka build: program too large for the macOS payload slot (%zu bytes, max %u)\n", blob.len, SLOT_SIZE - 36); return EXIT_RUNTIME; }
        memset(pos, 0, 36);
        memcpy(pos, fk, flen);
        pos[32] = (char)(blob.len & 0xFF); pos[33] = (char)((blob.len >> 8) & 0xFF);
        pos[34] = (char)((blob.len >> 16) & 0xFF); pos[35] = (char)((blob.len >> 24) & 0xFF);
        memcpy(pos + 36, blob.buf, blob.len);
        if (plat_write_file(out, data, elen, 0) < 0) { fprintf(stderr, "waka build: cannot write %s\n", out); return EXIT_RUNTIME; }
    }
#else
    {
        SB tr;
        uint64_t off = elen;
        if (elen >= 24 && !memcmp(data + elen - 12, PAYLOAD_MAGIC, 12)) {
            /* building from an already-built program: strip its payload */
            off = (uint64_t)rd32((unsigned char *)data + elen - 24) | ((uint64_t)rd32((unsigned char *)data + elen - 20) << 32);
            elen = (size_t)off;
        }
        sb_init(&tr);
        wr32(&tr, (uint32_t)(off & 0xFFFFFFFFu));
        wr32(&tr, (uint32_t)(off >> 32));
        wr32(&tr, (uint32_t)blob.len);
        sb_put(&tr, PAYLOAD_MAGIC, 12);
        if (plat_write_file(out, data, elen, 0) < 0 || plat_write_file(out, blob.buf, blob.len, 1) < 0 || plat_write_file(out, tr.buf, tr.len, 1) < 0) {
            fprintf(stderr, "waka build: cannot write %s\n", out);
            return EXIT_RUNTIME;
        }
        sb_free(&tr);
    }
#endif
    plat_chmod_exec(out);
#ifdef __APPLE__
    {
        const char *av[5];
        plat_proc_result r;
        av[0] = "codesign"; av[1] = "-s"; av[2] = "-"; av[3] = "-f"; av[4] = NULL;
        {
            const char *av2[6];
            av2[0] = "codesign"; av2[1] = "-s"; av2[2] = "-"; av2[3] = "-f"; av2[4] = out; av2[5] = NULL;
            plat_run(av2, NULL, NULL, 0, 60, 0, 0, &r);
            if (r.status != 0) fprintf(stderr, "waka build: warning: ad-hoc code signing failed: %s\n", r.err);
            plat_proc_result_free(&r);
        }
        (void)av;
    }
#endif
    free(data);
    free(exe);
    if (o->json) {
        SB j;
        sb_init(&j);
        sb_puts(&j, "{\"ok\":true,\"output\":");
        json_escape(&j, out, (size_t)-1);
        sb_printf(&j, ",\"files\":%d,\"bytes\":%zu}\n", nvfiles, blob.len);
        fwrite(j.buf, 1, j.len, stdout);
        sb_free(&j);
    } else if (!o->quiet) printf("Built %s (%d source file%s embedded)\n", out, nvfiles, nvfiles == 1 ? "" : "s");
    sb_free(&blob);
    return 0;
}

/* ═══════════════════════════ diagnostics output ═══════════════════════ */
static void print_diag_text(FILE *f, const Diag *d, const char *src) {
    const char *col = g_color ? (strcmp(d->severity, "error") ? "\033[33m" : "\033[31m") : "";
    const char *rst = g_color ? "\033[0m" : "", *dim = g_color ? "\033[2m" : "";
    fprintf(f, "%s:%d:%d: %s%s%s[%s]: %s\n", d->file ? d->file : "<input>", d->line, d->col, col, d->severity, rst,
            d->code ? d->code : "error", d->message ? d->message : "");
    if (src && d->line > 0) {
        const char *s = src;
        int ln = 1, k;
        while (*s && ln < d->line) { if (*s == '\n') ln++; s++; }
        if (*s) {
            const char *e = strchr(s, '\n');
            size_t n = e ? (size_t)(e - s) : strlen(s);
            if (n && s[n - 1] == '\r') n--;
            fprintf(f, "%s%5d |%s %.*s\n", dim, d->line, rst, (int)n, s);
            fprintf(f, "%s      |%s ", dim, rst);
            for (k = 1; k < d->col && (size_t)(k - 1) < n; k++) fputc(s[k - 1] == '\t' ? '\t' : ' ', f);
            fprintf(f, "%s^%s\n", col, rst);
        }
    }
    if (d->hint) fprintf(f, "  hint: %s\n", d->hint);
}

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

/* ═══════════════════════════ run / eval ═══════════════════════════════ */
static volatile int run_finished;
static volatile int watchdog_json;
static double watchdog_secs;

static void watchdog(void *arg) {
    double end = plat_monotonic() + watchdog_secs;
    (void)arg;
    while (!run_finished && plat_monotonic() < end) plat_sleep(0.05);
    if (run_finished) return;
    fflush(stdout);
    if (watchdog_json)
        printf("{\"ok\":false,\"exit_code\":124,\"stdout\":\"\",\"stderr\":\"\",\"error\":{\"kind\":\"limit\",\"message\":\"time limit of %g seconds exceeded (program was unresponsive)\",\"file\":\"\",\"line\":0,\"col\":0,\"stack\":[]},\"timed_out\":true}\n", watchdog_secs - 2);
    else
        fprintf(stderr, "\nwaka: time limit of %g seconds exceeded\n", watchdog_secs - 2);
    fflush(stdout);
    fflush(stderr);
    _Exit(EXIT_TIMEOUT);
}

static int run_source(const char *file, char *src, size_t len, int argc, char **argv, Opts *o, int eval_mode) {
    WThread *th = thread_current();
    Diag d;
    Program *p;
    Interp *I;
    Ctx *T;
    SB out, err;
    int rc = 0;
    double t0 = plat_monotonic();
    Value last = v_none();
    int has_value = 0;
    sb_init(&out);
    sb_init(&err);
    finalize_policy(&o->pol);
    if (o->pol.timeout > 0) {
        watchdog_secs = o->pol.timeout + 2;
        watchdog_json = o->json;
        plat_thread_start(watchdog, NULL, 0);
    }
    p = parse_program(src, len, file, 0, &d);
    if (!p) {
        if (o->json) {
            SB j;
            sb_init(&j);
            sb_puts(&j, "{\"ok\":false,\"exit_code\":2,\"stdout\":\"\",\"stderr\":\"\",\"error\":{\"kind\":\"syntax\",\"message\":");
            json_escape(&j, d.message ? d.message : "syntax error", (size_t)-1);
            sb_puts(&j, ",\"file\":");
            json_escape(&j, file, (size_t)-1);
            sb_printf(&j, ",\"line\":%d,\"col\":%d,\"stack\":[]},\"diagnostics\":[", d.line, d.col);
            diag_json(&j, &d);
            sb_puts(&j, "]}\n");
            fwrite(j.buf, 1, j.len, stdout);
            sb_free(&j);
        } else print_diag_text(stderr, &d, src);
        return EXIT_USAGE;
    }
    I = interp_new(file, src, &o->pol);
    I->color = g_color;
    I->json_mode = o->json;
    if (o->has_seed) rng_seed(I, o->seed);
    {
        char **av = (char **)malloc(sizeof(char *) * (size_t)(argc + 2));
        int k;
        av[0] = (char *)file;
        for (k = 0; k < argc; k++) av[k + 1] = argv[k];
        interp_set_args(I, argc + 1, av);
        free(av);
    }
    if (o->json) {
        I->out.f = NULL; I->out.buf = &out;
        I->err.f = NULL; I->err.buf = &err;
    }
    if (o->pol.max_output) { I->out.limit = o->pol.max_output; I->err.limit = o->pol.max_output; }
    T = ctx_new(I, th);
    interp_expand_macros(I, p);
    if (eval_mode) {
        last = interp_eval_repl(T, p, &has_value);
        if (!T->sig && has_value && last.t != T_NONE && !o->json) {
            SB r;
            sb_init(&r);
            value_repr(T, last, &r);
            sb_putc(&r, '\n');
            sink_write(I, 0, r.buf, r.len);
            sb_free(&r);
        }
    } else interp_run(T, p, NULL);
    if (I->out.f) fflush(I->out.f);
    if (T->sig == SIG_EXIT) rc = (int)T->sigval.u.i;
    else if (T->sig == SIG_ERROR || T->sig == SIG_PANIC) {
        rc = (T->errkind && !strcmp(T->errkind, "limit") && strstr(cstr(T->errmsg), "time limit")) ? EXIT_TIMEOUT : EXIT_RUNTIME;
        if (!o->json) interp_print_error(T, stderr, g_color);
    }
    run_finished = 1;
    if (o->json) {
        SB j;
        sb_init(&j);
        sb_printf(&j, "{\"ok\":%s,\"exit_code\":%d,\"stdout\":", rc == 0 ? "true" : "false", rc);
        json_escape(&j, out.buf ? out.buf : "", out.len);
        sb_puts(&j, ",\"stderr\":");
        json_escape(&j, err.buf ? err.buf : "", err.len);
        sb_puts(&j, ",\"error\":");
        if (T->sig == SIG_ERROR || T->sig == SIG_PANIC) { char *e = interp_error_json(T); sb_puts(&j, e); free(e); }
        else sb_puts(&j, "null");
        if (eval_mode) {
            sb_puts(&j, ",\"value\":");
            if (has_value && !T->sig) { SB r; sb_init(&r); value_repr(T, last, &r); json_escape(&j, r.buf ? r.buf : "", r.len); sb_free(&r); }
            else sb_puts(&j, "null");
        }
        sb_printf(&j, ",\"duration_ms\":%.1f,\"truncated\":%s}\n", (plat_monotonic() - t0) * 1000.0, (I->out.truncated || I->err.truncated) ? "true" : "false");
        fwrite(j.buf, 1, j.len, stdout);
        sb_free(&j);
    }
    sb_free(&out);
    sb_free(&err);
    fflush(stdout);
    fflush(stderr);
    return rc;
}

static int cmd_run(int argc, char **argv, Opts *o) {
    const char *file;
    char *src;
    size_t len;
    int first = parse_opts(argc, argv, 0, o, 1);
    if (o->eval_code) return run_source("<eval>", (char *)o->eval_code, strlen(o->eval_code), argc - first, argv + first, o, 1);
    if (first >= argc) { fprintf(stderr, "usage: waka run <file.wk|-> [args...]\n"); return EXIT_USAGE; }
    file = argv[first];
    if (!strcmp(file, "-")) {
        SB sb;
        char buf[8192];
        size_t n;
        sb_init(&sb);
        while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) sb_put(&sb, buf, n);
        src = sb_take(&sb);
        len = strlen(src);
        file = "<stdin>";
    } else {
        src = plat_read_file(file, &len);
        if (!src) {
            if (o->json) printf("{\"ok\":false,\"exit_code\":2,\"stdout\":\"\",\"stderr\":\"\",\"error\":{\"kind\":\"io\",\"message\":\"file not found: %s\",\"file\":\"\",\"line\":0,\"col\":0,\"stack\":[]}}\n", file);
            else fprintf(stderr, "waka: file not found: %s\n", file);
            return EXIT_USAGE;
        }
    }
    return run_source(file, src, len, argc - first - 1, argv + first + 1, o, 0);
}

static int cmd_eval(int argc, char **argv, Opts *o) {
    int first = parse_opts(argc, argv, 0, o, 1);
    SB code;
    int i;
    if (first >= argc && !o->eval_code) {
        char buf[8192];
        size_t n;
        sb_init(&code);
        while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) sb_put(&code, buf, n);
        return run_source("<eval>", sb_take(&code), code.len, 0, NULL, o, 1);
    }
    if (o->eval_code) return run_source("<eval>", (char *)o->eval_code, strlen(o->eval_code), argc - first, argv + first, o, 1);
    sb_init(&code);
    sb_puts(&code, argv[first]);
    i = first + 1;
    {
        char *src = sb_take(&code);
        return run_source("<eval>", src, strlen(src), argc - i, argv + i, o, 1);
    }
}

/* ═══════════════════════════ check / fmt ══════════════════════════════ */
static int cmd_check(int argc, char **argv, Opts *o) {
    int first = parse_opts(argc, argv, 0, o, 0), i, total_err = 0, total_warn = 0, nfiles = 0;
    SB j;
    sb_init(&j);
    if (o->json) sb_puts(&j, "{\"files\":[");
    for (i = 0; i < argc; i++) {
        const char *file = argv[i];
        size_t len;
        char *src;
        Diag pd, *ds = NULL;
        int nd = 0, k, errs = 0;
        Program *p;
        if (argv[i][0] == '-' && strcmp(argv[i], "-")) continue;
        (void)first;
        if (!strcmp(file, "-")) {
            SB sb;
            char buf[8192];
            size_t n;
            sb_init(&sb);
            while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) sb_put(&sb, buf, n);
            len = sb.len;
            src = sb_take(&sb);
            file = "<stdin>";
        } else src = plat_read_file(file, &len);
        if (!src) {
            if (!o->json) fprintf(stderr, "waka check: file not found: %s\n", file);
            total_err++;
            continue;
        }
        if (o->json && nfiles) sb_putc(&j, ',');
        nfiles++;
        {
            extern int has_template_tags(const char *s);
            extern char *compile_template(const char *src, size_t n);
            if (has_template_tags(src)) { char *c = compile_template(src, len); free(src); src = c; len = strlen(c); }
        }
        p = parse_program(src, len, file, 0, &pd);
        if (!p) { ds = &pd; nd = 1; errs = 1; }
        else errs = check_program(p, &ds, &nd);
        if (o->json) {
            sb_puts(&j, "{\"file\":");
            json_escape(&j, file, (size_t)-1);
            sb_puts(&j, ",\"diagnostics\":[");
            for (k = 0; k < nd; k++) { if (k) sb_putc(&j, ','); diag_json(&j, &ds[k]); }
            sb_puts(&j, "]}");
        } else {
            for (k = 0; k < nd; k++) print_diag_text(stdout, &ds[k], src);
        }
        total_err += errs;
        for (k = 0; k < nd; k++) if (strcmp(ds[k].severity, "error")) total_warn++;
        if (!o->json) {
            if (errs) printf("%s: %d error(s), %d warning(s)\n", file, errs, nd - errs);
            else if (nd) printf("%s: OK with %d warning(s)\n", file, nd);
            else if (!o->quiet) printf("%s: OK\n", file);
        }
    }
    if (!nfiles && !total_err) { fprintf(stderr, "usage: waka check <file.wk>...\n"); return EXIT_USAGE; }
    if (o->json) {
        sb_printf(&j, "],\"errors\":%d,\"warnings\":%d,\"ok\":%s}\n", total_err, total_warn, total_err ? "false" : "true");
        fwrite(j.buf, 1, j.len, stdout);
    }
    sb_free(&j);
    return total_err ? EXIT_CHECK : 0;
}

static int cmd_fmt(int argc, char **argv, Opts *o) {
    int i, bad = 0, n = 0, changed = 0;
    SB j;
    parse_opts(argc, argv, 0, o, 0);
    sb_init(&j);
    if (o->json) sb_puts(&j, "{\"files\":[");
    for (i = 0; i < argc; i++) {
        const char *file = argv[i];
        size_t len;
        char *src;
        SB out;
        Diag d;
        int same;
        if (argv[i][0] == '-' && strcmp(argv[i], "-")) continue;
        if (!strcmp(file, "-")) {
            SB sb;
            char buf[8192];
            size_t k;
            sb_init(&sb);
            while ((k = fread(buf, 1, sizeof buf, stdin)) > 0) sb_put(&sb, buf, k);
            len = sb.len;
            src = sb_take(&sb);
            file = "<stdin>";
            o->to_stdout = 1;
        } else src = plat_read_file(file, &len);
        if (!src) { fprintf(stderr, "waka fmt: file not found: %s\n", file); bad = 1; continue; }
        sb_init(&out);
        if (o->json && n) sb_putc(&j, ',');
        n++;
        if (fmt_source(src, len, file, &out, &d) < 0) {
            if (o->json) { sb_puts(&j, "{\"file\":"); json_escape(&j, file, (size_t)-1); sb_puts(&j, ",\"ok\":false,\"error\":"); diag_json(&j, &d); sb_putc(&j, '}'); }
            else print_diag_text(stderr, &d, src);
            bad = 1;
            continue;
        }
        same = out.len == len && !memcmp(out.buf, src, len);
        if (!same) changed++;
        if (o->json) {
            sb_puts(&j, "{\"file\":");
            json_escape(&j, file, (size_t)-1);
            sb_printf(&j, ",\"ok\":true,\"changed\":%s", same ? "false" : "true");
            if (o->to_stdout || o->check_only) { sb_puts(&j, ",\"formatted\":"); json_escape(&j, out.buf ? out.buf : "", out.len); }
            sb_putc(&j, '}');
        }
        if (o->check_only) {
            if (!same) { bad = 1; if (!o->json) printf("%s: needs formatting\n", file); }
            else if (!o->json && !o->quiet) printf("%s: OK\n", file);
        } else if (o->to_stdout) {
            if (!o->json) fwrite(out.buf ? out.buf : "", 1, out.len, stdout);
        } else if (!same) {
            if (plat_write_file(file, out.buf, out.len, 0) < 0) { fprintf(stderr, "waka fmt: cannot write %s\n", file); bad = 1; }
            else if (!o->json && !o->quiet) printf("Formatted %s\n", file);
        } else if (!o->json && !o->quiet) printf("%s: already formatted\n", file);
        sb_free(&out);
        free(src);
    }
    if (!n && !bad) { fprintf(stderr, "usage: waka fmt <file.wk>... [--check] [--stdout]\n"); return EXIT_USAGE; }
    if (o->json) { sb_printf(&j, "],\"changed\":%d,\"ok\":%s}\n", changed, bad ? "false" : "true"); fwrite(j.buf, 1, j.len, stdout); }
    sb_free(&j);
    return bad ? 1 : 0;
}

/* ═══════════════════════════ repl ═════════════════════════════════════ */
static int cmd_repl(Opts *o) {
    Interp *I;
    Ctx *T;
    SB buf;
    char line[8192];
    if (o->jsonl) return agent_repl_jsonl(&o->pol);
    finalize_policy(&o->pol);
    I = interp_new("<repl>", NULL, &o->pol);
    I->color = g_color;
    T = ctx_new(I, thread_current());
    printf("%sType WakaWaka code. A blank line runs a multi-line block. 'exit' or Ctrl+D quits. 'waka doc' for help.\n", BANNER);
    sb_init(&buf);
    for (;;) {
        size_t n;
        printf(buf.len ? "... " : "wk> ");
        fflush(stdout);
        BLOCKING_BEGIN(T);
        if (!fgets(line, sizeof line, stdin)) { BLOCKING_END(T); printf("\n"); break; }
        BLOCKING_END(T);
        n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!buf.len && (!strcmp(line, "exit") || !strcmp(line, "quit"))) break;
        if (n) {
            sb_puts(&buf, line);
            sb_putc(&buf, '\n');
            /* run immediately when the input looks complete (balanced braces and no trailing operator) */
            {
                int depth = 0;
                size_t k;
                int instr = 0;
                for (k = 0; k < buf.len; k++) {
                    char c = buf.buf[k];
                    if (c == '"' && (k == 0 || buf.buf[k - 1] != '\\')) instr = !instr;
                    if (instr) continue;
                    if (c == '{' || c == '(' || c == '[') depth++;
                    else if (c == '}' || c == ')' || c == ']') depth--;
                }
                if (depth > 0) continue;
            }
        } else if (!buf.len) continue;
        {
            Diag d;
            Program *p = parse_program(buf.buf, buf.len, "<repl>", 0, &d);
            if (!p) {
                if (strstr(d.message ? d.message : "", "end of file") && n) continue;
                print_diag_text(stdout, &d, buf.buf);
            } else {
                int has;
                Value v;
                T->sig = SIG_NONE;
                interp_expand_macros(I, p);
                v = interp_eval_repl(T, p, &has);
                fflush(stdout);
                if (T->sig == SIG_EXIT) return (int)T->sigval.u.i;
                if (T->sig == SIG_ERROR || T->sig == SIG_PANIC) interp_print_error(T, stdout, g_color);
                else if (has && v.t != T_NONE) {
                    SB r;
                    sb_init(&r);
                    value_repr(T, v, &r);
                    printf("%s=> %s%s\n", g_color ? "\033[36m" : "", r.buf, g_color ? "\033[0m" : "");
                    sb_free(&r);
                }
                T->sig = SIG_NONE;
            }
            buf.len = 0;
            if (buf.buf) buf.buf[0] = 0;
        }
    }
    return 0;
}

/* ═══════════════════════════ doc / version ════════════════════════════ */
static int cmd_doc(int argc, char **argv, Opts *o) {
    const char *topic = "index";
    int i;
    for (i = 0; i < argc; i++) if (argv[i][0] != '-') { topic = argv[i]; break; }
    parse_opts(argc, argv, 0, o, 0);
    {
        const char *t = docs_topic(topic);
        if (!t) {
            SB sb;
            sb_init(&sb);
            docs_list(&sb);
            fprintf(stderr, "waka doc: unknown topic '%s'. Topics:\n%s", topic, sb.buf);
            sb_free(&sb);
            return EXIT_USAGE;
        }
        if (o->json) { SB j; sb_init(&j); sb_puts(&j, "{\"topic\":"); json_escape(&j, topic, (size_t)-1); sb_puts(&j, ",\"text\":"); json_escape(&j, t, (size_t)-1); sb_puts(&j, "}\n"); fwrite(j.buf, 1, j.len, stdout); sb_free(&j); }
        else fputs(t, stdout);
    }
    return 0;
}

static int cmd_version(Opts *o) {
    const char *cc =
#if defined(__clang__)
        "clang " __clang_version__;
#elif defined(__GNUC__)
        "gcc " __VERSION__;
#elif defined(_MSC_VER)
        "msvc";
#else
        "cc";
#endif
    if (o->json) printf("{\"name\":\"wakawaka\",\"version\":\"%s\",\"platform\":\"%s\",\"compiler\":\"%s\",\"pointer_bits\":%d}\n", WAKA_VERSION, PLAT_NAME, cc, (int)(sizeof(void *) * 8));
    else printf("WakaWaka %s (%s, %d-bit, built with %s)\n", WAKA_VERSION, PLAT_NAME, (int)(sizeof(void *) * 8), cc);
    return 0;
}

/* ═══════════════════════════ entry ════════════════════════════════════ */
typedef struct MainArgs { int argc; char **argv; int rc; int done; plat_mutex m; plat_cond c; } MainArgs;

static int dispatch(int argc, char **argv) {
    Opts o;
    const char *cmd;
    memset(&o, 0, sizeof o);
    o.port = 8080;
    o.host = "127.0.0.1";
    if (embedded_main) {
        /* standalone executable built with `waka build`: all args go to the program */
        size_t len = 0;
        const char *vs = vfs_read(embedded_main, &len);
        char *src = wk_strndup(vs, len);
        return run_source(embedded_main, src, len, argc - 1, argv + 1, &o, 0);
    }
    if (argc < 2) { usage(stdout); return 0; }
    cmd = argv[1];
    if (!strcmp(cmd, "run")) return cmd_run(argc - 2, argv + 2, &o);
    if (!strcmp(cmd, "eval") || !strcmp(cmd, "-e")) return cmd_eval(argc - 2, argv + 2, &o);
    if (!strcmp(cmd, "check")) return cmd_check(argc - 2, argv + 2, &o);
    if (!strcmp(cmd, "fmt")) return cmd_fmt(argc - 2, argv + 2, &o);
    if (!strcmp(cmd, "build")) { int first = parse_opts(argc - 2, argv + 2, 0, &o, 0); (void)first; { int k, n = 0; char **pos = (char **)malloc(sizeof(char *) * (size_t)argc); for (k = 2; k < argc; k++) { if (!strcmp(argv[k], "-o") || !strcmp(argv[k], "--output")) { k++; continue; } if (argv[k][0] != '-') pos[n++] = argv[k]; } return cmd_build(n, pos, &o); } }
    if (!strcmp(cmd, "serve")) {
        const char *dir = ".";
        int k;
        parse_opts(argc - 2, argv + 2, 0, &o, 0);
        for (k = 2; k < argc; k++) {
            if (!strcmp(argv[k], "--port") || !strcmp(argv[k], "-p") || !strcmp(argv[k], "--host") || !strcmp(argv[k], "--timeout") || !strcmp(argv[k], "--max-memory")) { k++; continue; }
            if (argv[k][0] != '-') { dir = argv[k]; break; }
        }
        finalize_policy(&o.pol);
        return serve_main(dir, o.host, o.port, &o.pol, o.quiet);
    }
    if (!strcmp(cmd, "repl")) { parse_opts(argc - 2, argv + 2, 0, &o, 0); return cmd_repl(&o); }
    if (!strcmp(cmd, "mcp")) return agent_mcp_main(argc - 2, argv + 2);
    if (!strcmp(cmd, "doc") || !strcmp(cmd, "docs")) return cmd_doc(argc - 2, argv + 2, &o);
    if (!strcmp(cmd, "version") || !strcmp(cmd, "--version") || !strcmp(cmd, "-V")) { parse_opts(argc - 2, argv + 2, 0, &o, 0); return cmd_version(&o); }
    if (!strcmp(cmd, "help") || !strcmp(cmd, "--help") || !strcmp(cmd, "-h")) { usage(stdout); return 0; }
    {
        /* `waka file.wk` is shorthand for `waka run file.wk` */
        size_t n = strlen(cmd);
        if (n > 3 && !strcmp(cmd + n - 3, ".wk")) return cmd_run(argc - 1, argv + 1, &o);
    }
    fprintf(stderr, "waka: unknown command '%s'\n\n", cmd);
    usage(stderr);
    return EXIT_USAGE;
}

static void main_thread2(MainArgs *ma, void *base) {
    WThread *th = thread_register(base);
    int rc;
    gil_acquire(th);
    rc = dispatch(ma->argc, ma->argv);
    fflush(stdout);
    fflush(stderr);
    plat_mutex_lock(&ma->m);
    ma->rc = rc;
    ma->done = 1;
    plat_cond_signal(&ma->c);
    plat_mutex_unlock(&ma->m);
    /* keep the GIL: the process exits from the main thread */
}
static void main_thread(void *arg) {
    volatile char base = 0;
    main_thread2((MainArgs *)arg, (void *)&base);
}

int main(int argc, char **argv) {
    MainArgs ma;
    const char *nc = getenv("NO_COLOR");
    plat_console_init();
    argv = plat_utf8_argv(argc, argv);
    gc_init();
    g_color = plat_isatty(2) && !(nc && *nc);
    if (getenv("WAKA_COLOR")) g_color = 1;
    detect_payload();
#ifdef WAKA_SLOT_PAYLOAD
    (void)payload_slot[0];
#endif
    memset(&ma, 0, sizeof ma);
    ma.argc = argc;
    ma.argv = argv;
    plat_mutex_init(&ma.m);
    plat_cond_init(&ma.c);
    /* run on a thread with a large stack so deep recursion works on every OS */
    if (plat_thread_start(main_thread, &ma, (size_t)256 << 20) != 0) main_thread(&ma);
    plat_mutex_lock(&ma.m);
    while (!ma.done) plat_cond_wait(&ma.c, &ma.m);
    plat_mutex_unlock(&ma.m);
    fflush(stdout);
    fflush(stderr);
    return ma.rc;
}
