/* plat.c — POSIX and Win32 implementations of plat.h */
#if !defined(_WIN32)
#  ifndef _GNU_SOURCE
#    define _GNU_SOURCE
#  endif
#  ifndef _DARWIN_C_SOURCE
#    define _DARWIN_C_SOURCE
#  endif
#endif
#include "plat.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <math.h>

static char *p_strdup(const char *s) {
    size_t n = strlen(s);
    char *r = (char *)malloc(n + 1);
    memcpy(r, s, n + 1);
    return r;
}

static int cmp_names(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

char *plat_read_file(const char *path, size_t *len) {
    FILE *f = plat_fopen(path, "rb");
    size_t cap = 65536, n = 0, r;
    char *buf;
    if (!f) return NULL;
    buf = (char *)malloc(cap + 1);
    while ((r = fread(buf + n, 1, cap - n, f)) > 0) {
        n += r;
        if (n == cap) { cap *= 2; buf = (char *)realloc(buf, cap + 1); }
    }
    fclose(f);
    buf[n] = 0;
    if (len) *len = n;
    return buf;
}

int plat_write_file(const char *path, const void *data, size_t len, int append) {
    FILE *f = plat_fopen(path, append ? "ab" : "wb");
    size_t w;
    if (!f) return -1;
    w = len ? fwrite(data, 1, len, f) : 0;
    if (fclose(f) != 0 || w != len) return -1;
    return 0;
}

int plat_mkdirs(const char *path) {
    char *p = p_strdup(path), *s;
    size_t n = strlen(p);
    int rc = 0;
    while (n > 1 && (p[n - 1] == '/' || p[n - 1] == '\\')) p[--n] = 0;
    for (s = p + 1; *s; s++) {
        if (*s == '/' || *s == '\\') {
            char c = *s;
            *s = 0;
#ifdef _WIN32
            if (!(s - p == 2 && p[1] == ':'))
#endif
            if (!plat_isdir(p)) plat_mkdir(p);
            *s = c;
        }
    }
    if (!plat_isdir(p)) rc = plat_mkdir(p);
    free(p);
    return rc;
}

int plat_is_abs(const char *path) {
#ifdef _WIN32
    if (path[0] == '\\' || path[0] == '/') return 1;
    if (path[0] && path[1] == ':') return 1;
    return 0;
#else
    return path[0] == '/';
#endif
}

/* normalise an absolute path: collapse ., .., duplicate separators */
static char *normalise_abs(const char *abs) {
    size_t n = strlen(abs), i = 0, o = 0, root = 0;
    char *out = (char *)malloc(n + 2);
#ifdef _WIN32
    const char sep = '\\';
    if (n >= 2 && abs[1] == ':') { out[o++] = abs[0]; out[o++] = ':'; i = 2; }
    else if (n >= 2 && (abs[0] == '\\' || abs[0] == '/') && (abs[1] == '\\' || abs[1] == '/')) {
        out[o++] = '\\'; out[o++] = '\\'; i = 2; /* UNC */
    }
#else
    const char sep = '/';
#endif
    out[o++] = sep;
    root = o;
    while (i < n) {
        size_t j;
        while (i < n && (abs[i] == '/' || abs[i] == '\\')) i++;
        j = i;
        while (j < n && abs[j] != '/' && abs[j] != '\\') j++;
        if (j == i) break;
        if (j - i == 1 && abs[i] == '.') { /* skip */ }
        else if (j - i == 2 && abs[i] == '.' && abs[i + 1] == '.') {
            if (o > root) {
                o--;
                while (o > root && out[o - 1] != sep) o--;
            }
        } else {
            if (o > root && out[o - 1] != sep) out[o++] = sep;
            memcpy(out + o, abs + i, j - i);
            o += j - i;
        }
        i = j;
    }
    if (o > root && out[o - 1] == sep) o--;
    out[o] = 0;
    return out;
}

/* ════════════════════════════════════════════════════════════════════════ */
#ifdef _WIN32
/* ═════════════════════════════ Windows ══════════════════════════════════ */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <direct.h>
#include <process.h>
#include <sys/stat.h>
#include <bcrypt.h>
#include <shellapi.h>

const char PLAT_SEP = '\\';

static wchar_t *to_w(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = (wchar_t *)malloc(sizeof(wchar_t) * (n > 0 ? n : 1));
    if (n <= 0) { w[0] = 0; return w; }
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}
static char *from_w(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s = (char *)malloc(n > 0 ? n : 1);
    if (n <= 0) { s[0] = 0; return s; }
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}

void plat_mutex_init(plat_mutex *m) {
    CRITICAL_SECTION *cs = (CRITICAL_SECTION *)malloc(sizeof(CRITICAL_SECTION));
    InitializeCriticalSection(cs);
    m->impl = cs;
}
void plat_mutex_destroy(plat_mutex *m) { if (m->impl) { DeleteCriticalSection((CRITICAL_SECTION *)m->impl); free(m->impl); m->impl = NULL; } }
void plat_mutex_lock(plat_mutex *m) { EnterCriticalSection((CRITICAL_SECTION *)m->impl); }
void plat_mutex_unlock(plat_mutex *m) { LeaveCriticalSection((CRITICAL_SECTION *)m->impl); }
void plat_cond_init(plat_cond *c) {
    CONDITION_VARIABLE *cv = (CONDITION_VARIABLE *)malloc(sizeof(CONDITION_VARIABLE));
    InitializeConditionVariable(cv);
    c->impl = cv;
}
void plat_cond_destroy(plat_cond *c) { free(c->impl); c->impl = NULL; }
void plat_cond_wait(plat_cond *c, plat_mutex *m) {
    SleepConditionVariableCS((CONDITION_VARIABLE *)c->impl, (CRITICAL_SECTION *)m->impl, INFINITE);
}
int plat_cond_timedwait(plat_cond *c, plat_mutex *m, double seconds) {
    DWORD ms = seconds <= 0 ? 0 : (DWORD)(seconds * 1000.0 + 0.5);
    if (!SleepConditionVariableCS((CONDITION_VARIABLE *)c->impl, (CRITICAL_SECTION *)m->impl, ms))
        return GetLastError() == ERROR_TIMEOUT ? 1 : 0;
    return 0;
}
void plat_cond_signal(plat_cond *c) { WakeConditionVariable((CONDITION_VARIABLE *)c->impl); }
void plat_cond_broadcast(plat_cond *c) { WakeAllConditionVariable((CONDITION_VARIABLE *)c->impl); }

typedef struct { void (*fn)(void *); void *arg; } thr_start;
static unsigned __stdcall thr_tramp(void *p) {
    thr_start s = *(thr_start *)p;
    free(p);
    s.fn(s.arg);
    return 0;
}
int plat_thread_start(void (*fn)(void *), void *arg, size_t stack_size) {
    thr_start *s = (thr_start *)malloc(sizeof *s);
    uintptr_t h;
    s->fn = fn; s->arg = arg;
    h = _beginthreadex(NULL, (unsigned)stack_size, thr_tramp, s, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!h) { free(s); return -1; }
    CloseHandle((HANDLE)h);
    return 0;
}
void plat_yield(void) { SwitchToThread(); }

double plat_time(void) {
    FILETIME ft;
    ULARGE_INTEGER u;
    GetSystemTimePreciseAsFileTime(&ft);
    u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
    return (double)(u.QuadPart - 116444736000000000ULL) / 1e7;
}
double plat_monotonic(void) {
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)freq.QuadPart;
}
void plat_sleep(double seconds) {
    if (seconds <= 0) { SwitchToThread(); return; }
    Sleep((DWORD)(seconds * 1000.0 + 0.5));
}
static void fill_tm(const struct tm *t, plat_tm *o) {
    o->year = t->tm_year + 1900; o->mon = t->tm_mon + 1; o->mday = t->tm_mday;
    o->hour = t->tm_hour; o->min = t->tm_min; o->sec = t->tm_sec;
    o->wday = t->tm_wday; o->yday = t->tm_yday + 1; o->isdst = t->tm_isdst;
}
int plat_localtime(double t, plat_tm *out) {
    __time64_t tt = (__time64_t)floor(t);
    struct tm tm;
    TIME_ZONE_INFORMATION tzi;
    DWORD r;
    long bias;
    if (_localtime64_s(&tm, &tt)) return -1;
    fill_tm(&tm, out);
    r = GetTimeZoneInformation(&tzi);
    bias = tzi.Bias + (tm.tm_isdst > 0 && r == TIME_ZONE_ID_DAYLIGHT ? tzi.DaylightBias : tzi.StandardBias);
    out->gmtoff = -bias * 60L;
    return 0;
}
int plat_gmtime(double t, plat_tm *out) {
    __time64_t tt = (__time64_t)floor(t);
    struct tm tm;
    if (_gmtime64_s(&tm, &tt)) return -1;
    fill_tm(&tm, out);
    out->gmtoff = 0;
    return 0;
}
double plat_mktime_local(const plat_tm *t) {
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = t->year - 1900; tm.tm_mon = t->mon - 1; tm.tm_mday = t->mday;
    tm.tm_hour = t->hour; tm.tm_min = t->min; tm.tm_sec = t->sec; tm.tm_isdst = -1;
    return (double)_mktime64(&tm);
}

FILE *plat_fopen(const char *path, const char *mode) {
    wchar_t *wp = to_w(path), *wm = to_w(mode);
    FILE *f = _wfopen(wp, wm);
    free(wp); free(wm);
    return f;
}
static DWORD attrs(const char *path) {
    wchar_t *w = to_w(path);
    DWORD a = GetFileAttributesW(w);
    free(w);
    return a;
}
int plat_exists(const char *path) { return attrs(path) != INVALID_FILE_ATTRIBUTES; }
int plat_isdir(const char *path) { DWORD a = attrs(path); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
int plat_isfile(const char *path) { DWORD a = attrs(path); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
int64_t plat_filesize(const char *path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    wchar_t *w = to_w(path);
    BOOL ok = GetFileAttributesExW(w, GetFileExInfoStandard, &d);
    free(w);
    if (!ok) return -1;
    return ((int64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
}
double plat_mtime(const char *path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    ULARGE_INTEGER u;
    wchar_t *w = to_w(path);
    BOOL ok = GetFileAttributesExW(w, GetFileExInfoStandard, &d);
    free(w);
    if (!ok) return -1;
    u.LowPart = d.ftLastWriteTime.dwLowDateTime; u.HighPart = d.ftLastWriteTime.dwHighDateTime;
    return (double)(u.QuadPart - 116444736000000000ULL) / 1e7;
}
int plat_mkdir(const char *path) {
    wchar_t *w = to_w(path);
    int r = CreateDirectoryW(w, NULL) ? 0 : (GetLastError() == ERROR_ALREADY_EXISTS ? 0 : -1);
    free(w);
    return r;
}
int plat_remove(const char *path) {
    wchar_t *w = to_w(path);
    int r;
    if (plat_isdir(path)) r = RemoveDirectoryW(w) ? 0 : -1;
    else r = DeleteFileW(w) ? 0 : -1;
    free(w);
    return r;
}
int plat_rename(const char *from, const char *to) {
    wchar_t *a = to_w(from), *b = to_w(to);
    int r = MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
    free(a); free(b);
    return r;
}
char *plat_getcwd(void) {
    wchar_t buf[4096];
    DWORD n = GetCurrentDirectoryW(4096, buf);
    if (!n || n >= 4096) return p_strdup(".");
    return from_w(buf);
}
int plat_chdir(const char *path) {
    wchar_t *w = to_w(path);
    int r = SetCurrentDirectoryW(w) ? 0 : -1;
    free(w);
    return r;
}
char **plat_listdir(const char *path, int *n) {
    size_t plen = strlen(path);
    char *pat = (char *)malloc(plen + 3);
    wchar_t *wpat;
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int cnt = 0, cap = 16;
    char **out;
    memcpy(pat, path, plen);
    if (plen && path[plen - 1] != '\\' && path[plen - 1] != '/') pat[plen++] = '\\';
    pat[plen++] = '*'; pat[plen] = 0;
    wpat = to_w(pat);
    free(pat);
    h = FindFirstFileW(wpat, &fd);
    free(wpat);
    if (h == INVALID_HANDLE_VALUE) { *n = 0; return NULL; }
    out = (char **)malloc(sizeof(char *) * cap);
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (cnt == cap) { cap *= 2; out = (char **)realloc(out, sizeof(char *) * cap); }
        out[cnt++] = from_w(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    qsort(out, cnt, sizeof(char *), cmp_names);
    *n = cnt;
    return out;
}
char *plat_realpath(const char *path) {
    wchar_t *w = to_w(path), buf[4096];
    DWORD n = GetFullPathNameW(w, 4096, buf, NULL);
    char *s, *r;
    free(w);
    if (!n || n >= 4096) return p_strdup(path);
    s = from_w(buf);
    r = normalise_abs(s);
    free(s);
    return r;
}
char *plat_exe_path(void) {
    wchar_t buf[4096];
    DWORD n = GetModuleFileNameW(NULL, buf, 4096);
    if (!n || n >= 4096) return NULL;
    return from_w(buf);
}
char *plat_temp_override;
char *plat_temp_dir(void) {
    wchar_t buf[MAX_PATH + 2];
    DWORD n;
    char *s;
    size_t l;
    if (plat_temp_override) return p_strdup(plat_temp_override);
    n = GetTempPathW(MAX_PATH + 1, buf);
    if (!n) return p_strdup(".");
    s = from_w(buf);
    l = strlen(s);
    if (l > 1 && (s[l - 1] == '\\' || s[l - 1] == '/')) s[l - 1] = 0;
    return s;
}
int plat_chmod_exec(const char *path) { (void)path; return 0; }

const char *plat_getenv(const char *name) { return getenv(name); }
char *plat_getenv_dup(const char *name) {
    wchar_t *w = to_w(name), *buf;
    DWORD n = GetEnvironmentVariableW(w, NULL, 0);
    char *r;
    if (!n) { free(w); return NULL; }
    buf = (wchar_t *)malloc(sizeof(wchar_t) * n);
    GetEnvironmentVariableW(w, buf, n);
    r = from_w(buf);
    free(w); free(buf);
    return r;
}
int plat_setenv(const char *name, const char *value) {
    wchar_t *a = to_w(name), *b = to_w(value);
    int r = SetEnvironmentVariableW(a, b) ? 0 : -1;
    _wputenv_s(a, b);
    free(a); free(b);
    return r;
}
int plat_pid(void) { return (int)GetCurrentProcessId(); }
char *plat_hostname(void) {
    wchar_t buf[256];
    DWORD n = 256;
    if (!GetComputerNameExW(ComputerNameDnsHostname, buf, &n)) return p_strdup("localhost");
    return from_w(buf);
}
char *plat_username(void) {
    char *u = plat_getenv_dup("USERNAME");
    return u ? u : p_strdup("");
}
int plat_isatty(int fd) { return _isatty(fd); }
void plat_console_init(void) {
    HANDLE h;
    DWORD mode;
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (GetConsoleMode(h, &mode)) SetConsoleMode(h, mode | 0x0004 /* ENABLE_VIRTUAL_TERMINAL_PROCESSING */);
    h = GetStdHandle(STD_ERROR_HANDLE);
    if (GetConsoleMode(h, &mode)) SetConsoleMode(h, mode | 0x0004);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);
}
int plat_cpu_count(void) { SYSTEM_INFO si; GetSystemInfo(&si); return (int)si.dwNumberOfProcessors; }
char **plat_utf8_argv(int argc, char **argv) {
    int n = 0, i;
    LPWSTR *w = CommandLineToArgvW(GetCommandLineW(), &n);
    char **out;
    (void)argc;
    if (!w) return argv;
    out = (char **)malloc(sizeof(char *) * (n + 1));
    for (i = 0; i < n; i++) out[i] = from_w(w[i]);
    out[n] = NULL;
    LocalFree(w);
    return out;
}

/* ── processes ── */
static void append_quoted(wchar_t **buf, size_t *len, size_t *cap, const wchar_t *arg) {
    size_t i, need = wcslen(arg) * 2 + 4;
    int quote = (*arg == 0) || wcspbrk(arg, L" \t\"") != NULL;
    if (*len + need >= *cap) { *cap = (*len + need) * 2; *buf = (wchar_t *)realloc(*buf, sizeof(wchar_t) * *cap); }
    if (*len) (*buf)[(*len)++] = L' ';
    if (!quote) { wcscpy(*buf + *len, arg); *len += wcslen(arg); return; }
    (*buf)[(*len)++] = L'"';
    for (i = 0; arg[i]; i++) {
        size_t bs = 0;
        while (arg[i] == L'\\') { bs++; i++; }
        if (!arg[i]) { while (bs--) { (*buf)[(*len)++] = L'\\'; (*buf)[(*len)++] = L'\\'; } break; }
        if (arg[i] == L'"') { bs = bs * 2 + 1; }
        while (bs--) (*buf)[(*len)++] = L'\\';
        (*buf)[(*len)++] = arg[i];
    }
    (*buf)[(*len)++] = L'"';
    (*buf)[*len] = 0;
}
static wchar_t *build_cmdline(const char *const *argv, const char *shell_cmd) {
    size_t len = 0, cap = 256;
    wchar_t *buf = (wchar_t *)malloc(sizeof(wchar_t) * cap);
    buf[0] = 0;
    if (shell_cmd) {
        wchar_t *w = to_w(shell_cmd);
        size_t need = wcslen(w) + 32;
        if (need > cap) { cap = need; buf = (wchar_t *)realloc(buf, sizeof(wchar_t) * cap); }
        wcscpy(buf, L"cmd.exe /d /s /c \"");
        wcscat(buf, w);
        wcscat(buf, L"\"");
        free(w);
        return buf;
    }
    for (; *argv; argv++) {
        wchar_t *w = to_w(*argv);
        append_quoted(&buf, &len, &cap, w);
        free(w);
    }
    return buf;
}

typedef struct { HANDLE h; char *buf; size_t len, cap, max; } pipe_reader;
static unsigned __stdcall reader_thread(void *p) {
    pipe_reader *r = (pipe_reader *)p;
    char tmp[8192];
    DWORD got;
    while (ReadFile(r->h, tmp, sizeof tmp, &got, NULL) && got > 0) {
        size_t take = got;
        if (r->max && r->len + take > r->max) take = r->max > r->len ? r->max - r->len : 0;
        if (r->len + take + 1 > r->cap) { r->cap = (r->len + take + 1) * 2; r->buf = (char *)realloc(r->buf, r->cap); }
        memcpy(r->buf + r->len, tmp, take);
        r->len += take;
    }
    return 0;
}
typedef struct { HANDLE h; const char *data; size_t len; } pipe_writer;
static unsigned __stdcall writer_thread(void *p) {
    pipe_writer *w = (pipe_writer *)p;
    size_t off = 0;
    DWORD put;
    while (off < w->len && WriteFile(w->h, w->data + off, (DWORD)(w->len - off > 65536 ? 65536 : w->len - off), &put, NULL)) off += put;
    CloseHandle(w->h);
    return 0;
}

int plat_run(const char *const *argv, const char *shell_cmd, const char *input, size_t inlen,
             double timeout, size_t max_out, int inherit_stderr, plat_proc_result *res) {
    SECURITY_ATTRIBUTES sa;
    HANDLE in_r = NULL, in_w = NULL, out_r = NULL, out_w = NULL, err_r = NULL, err_w = NULL;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    wchar_t *cmd;
    pipe_reader ro, re;
    pipe_writer wi;
    HANDLE th[3];
    int nth = 0;
    DWORD wait, code = 0;
    HANDLE job;
    memset(res, 0, sizeof *res);
    sa.nLength = sizeof sa; sa.bInheritHandle = TRUE; sa.lpSecurityDescriptor = NULL;
    CreatePipe(&in_r, &in_w, &sa, 0);
    CreatePipe(&out_r, &out_w, &sa, 0);
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    if (!inherit_stderr) { CreatePipe(&err_r, &err_w, &sa, 0); SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0); }
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_r; si.hStdOutput = out_w;
    si.hStdError = inherit_stderr ? GetStdHandle(STD_ERROR_HANDLE) : err_w;
    cmd = build_cmdline(argv, shell_cmd);
    job = CreateJobObjectW(NULL, NULL);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        memset(&li, 0, sizeof li);
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
    if (!CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
        free(cmd);
        CloseHandle(in_r); CloseHandle(in_w); CloseHandle(out_r); CloseHandle(out_w);
        if (err_r) { CloseHandle(err_r); CloseHandle(err_w); }
        if (job) CloseHandle(job);
        res->status = -1;
        res->out = p_strdup(""); res->err = p_strdup("could not start process");
        res->errlen = strlen(res->err);
        return -1;
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    free(cmd);
    CloseHandle(in_r); CloseHandle(out_w);
    if (err_w) CloseHandle(err_w);
    memset(&ro, 0, sizeof ro); memset(&re, 0, sizeof re);
    ro.h = out_r; ro.max = max_out; re.h = err_r; re.max = max_out;
    wi.h = in_w; wi.data = input ? input : ""; wi.len = input ? inlen : 0;
    th[nth++] = (HANDLE)_beginthreadex(NULL, 0, reader_thread, &ro, 0, NULL);
    if (err_r) th[nth++] = (HANDLE)_beginthreadex(NULL, 0, reader_thread, &re, 0, NULL);
    th[nth++] = (HANDLE)_beginthreadex(NULL, 0, writer_thread, &wi, 0, NULL);
    wait = WaitForSingleObject(pi.hProcess, timeout > 0 ? (DWORD)(timeout * 1000) : INFINITE);
    if (wait == WAIT_TIMEOUT) {
        res->timed_out = 1;
        if (job) TerminateJobObject(job, 137); else TerminateProcess(pi.hProcess, 137);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    GetExitCodeProcess(pi.hProcess, &code);
    WaitForMultipleObjects(nth, th, TRUE, 5000);
    while (nth--) CloseHandle(th[nth]);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    CloseHandle(out_r);
    if (err_r) CloseHandle(err_r);
    if (job) CloseHandle(job);
    res->status = res->timed_out ? 124 : (int)code;
    if (!ro.buf) ro.buf = (char *)malloc(1);
    ro.buf[ro.len] = 0;
    if (!re.buf) re.buf = (char *)malloc(1);
    re.buf[re.len] = 0;
    res->out = ro.buf; res->outlen = ro.len;
    res->err = re.buf; res->errlen = re.len;
    return 0;
}

char *plat_which(const char *prog) {
    wchar_t *w = to_w(prog), buf[4096];
    DWORD n = SearchPathW(NULL, w, L".exe", 4096, buf, NULL);
    free(w);
    if (!n || n >= 4096) return NULL;
    return from_w(buf);
}

struct plat_child {
    HANDLE proc, in_w, out_r;
    char *buf; size_t len, cap;
    HANDLE job;
};
plat_child *plat_child_spawn(const char *const *argv, int inherit_stderr) {
    SECURITY_ATTRIBUTES sa;
    HANDLE in_r, in_w, out_r, out_w, nul = INVALID_HANDLE_VALUE;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    wchar_t *cmd;
    plat_child *c;
    sa.nLength = sizeof sa; sa.bInheritHandle = TRUE; sa.lpSecurityDescriptor = NULL;
    if (!CreatePipe(&in_r, &in_w, &sa, 0)) return NULL;
    if (!CreatePipe(&out_r, &out_w, &sa, 0)) { CloseHandle(in_r); CloseHandle(in_w); return NULL; }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    if (!inherit_stderr) nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_r; si.hStdOutput = out_w;
    si.hStdError = inherit_stderr ? GetStdHandle(STD_ERROR_HANDLE) : nul;
    cmd = build_cmdline(argv, NULL);
    if (!CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        free(cmd);
        CloseHandle(in_r); CloseHandle(in_w); CloseHandle(out_r); CloseHandle(out_w);
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        return NULL;
    }
    free(cmd);
    CloseHandle(in_r); CloseHandle(out_w); CloseHandle(pi.hThread);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    c = (plat_child *)calloc(1, sizeof *c);
    c->proc = pi.hProcess; c->in_w = in_w; c->out_r = out_r;
    c->job = CreateJobObjectW(NULL, NULL);
    if (c->job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        memset(&li, 0, sizeof li);
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(c->job, JobObjectExtendedLimitInformation, &li, sizeof li);
        AssignProcessToJobObject(c->job, c->proc);
    }
    return c;
}
int plat_child_write(plat_child *c, const void *data, size_t len) {
    size_t off = 0;
    DWORD put;
    while (off < len) {
        if (!WriteFile(c->in_w, (const char *)data + off, (DWORD)(len - off), &put, NULL)) return -1;
        off += put;
    }
    return 0;
}
char *plat_child_readline(plat_child *c, double timeout, size_t *len) {
    double deadline = timeout > 0 ? plat_monotonic() + timeout : 0;
    for (;;) {
        size_t i;
        DWORD avail = 0, got;
        for (i = 0; i < c->len; i++) {
            if (c->buf[i] == '\n') {
                char *line = (char *)malloc(i + 1);
                memcpy(line, c->buf, i);
                line[i] = 0;
                if (i > 0 && line[i - 1] == '\r') line[i - 1] = 0;
                memmove(c->buf, c->buf + i + 1, c->len - i - 1);
                c->len -= i + 1;
                if (len) *len = strlen(line);
                return line;
            }
        }
        if (!PeekNamedPipe(c->out_r, NULL, 0, NULL, &avail, NULL)) return NULL;
        if (avail == 0) {
            if (deadline && plat_monotonic() > deadline) return NULL;
            if (WaitForSingleObject(c->proc, 0) == WAIT_OBJECT_0) {
                if (!PeekNamedPipe(c->out_r, NULL, 0, NULL, &avail, NULL) || avail == 0) return NULL;
            } else { Sleep(2); continue; }
        }
        if (c->len + avail + 1 > c->cap) { c->cap = (c->len + avail + 1) * 2; c->buf = (char *)realloc(c->buf, c->cap); }
        if (!ReadFile(c->out_r, c->buf + c->len, avail, &got, NULL) || got == 0) return NULL;
        c->len += got;
    }
}
int plat_child_alive(plat_child *c) { return WaitForSingleObject(c->proc, 0) == WAIT_TIMEOUT; }
void plat_child_kill(plat_child *c) {
    if (c->job) TerminateJobObject(c->job, 137); else TerminateProcess(c->proc, 137);
}
void plat_child_free(plat_child *c) {
    if (!c) return;
    if (plat_child_alive(c)) plat_child_kill(c);
    CloseHandle(c->in_w); CloseHandle(c->out_r); CloseHandle(c->proc);
    if (c->job) CloseHandle(c->job);
    free(c->buf);
    free(c);
}

static char dl_err[512];
void *plat_dlopen(const char *path) {
    wchar_t *w = to_w(path);
    HMODULE h = LoadLibraryExW(w, NULL, (plat_is_abs(path) ? 0x00000100 /* LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR */ | 0x00001000 /* DEFAULT_DIRS */ : 0));
    if (!h) h = LoadLibraryW(w);
    free(w);
    if (!h) snprintf(dl_err, sizeof dl_err, "LoadLibrary failed for %s (error %lu)", path, (unsigned long)GetLastError());
    return (void *)h;
}
void *plat_dlsym(void *lib, const char *name) { return (void *)GetProcAddress((HMODULE)lib, name); }
const char *plat_dlerror(void) { return dl_err; }

void plat_random_bytes(void *buf, size_t n) {
    if (BCryptGenRandom(NULL, (PUCHAR)buf, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        size_t i;
        for (i = 0; i < n; i++) ((unsigned char *)buf)[i] = (unsigned char)(rand() ^ (int)GetTickCount());
    }
}

int plat_net_init(void) {
    static int done = 0;
    WSADATA d;
    if (done) return 0;
    done = 1;
    return WSAStartup(MAKEWORD(2, 2), &d);
}
#define CLOSESOCK closesocket
typedef int socklen_t_;
#else
/* ═════════════════════════════ POSIX ════════════════════════════════════ */
#include <unistd.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <dlfcn.h>
#include <pwd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#if defined(__linux__)
#include <sys/syscall.h>
#endif

const char PLAT_SEP = '/';

void plat_mutex_init(plat_mutex *m) {
    pthread_mutex_t *p = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
    pthread_mutex_init(p, NULL);
    m->impl = p;
}
void plat_mutex_destroy(plat_mutex *m) { if (m->impl) { pthread_mutex_destroy((pthread_mutex_t *)m->impl); free(m->impl); m->impl = NULL; } }
void plat_mutex_lock(plat_mutex *m) { pthread_mutex_lock((pthread_mutex_t *)m->impl); }
void plat_mutex_unlock(plat_mutex *m) { pthread_mutex_unlock((pthread_mutex_t *)m->impl); }
void plat_cond_init(plat_cond *c) {
    pthread_cond_t *p = (pthread_cond_t *)malloc(sizeof(pthread_cond_t));
    pthread_cond_init(p, NULL);
    c->impl = p;
}
void plat_cond_destroy(plat_cond *c) { if (c->impl) { pthread_cond_destroy((pthread_cond_t *)c->impl); free(c->impl); c->impl = NULL; } }
void plat_cond_wait(plat_cond *c, plat_mutex *m) { pthread_cond_wait((pthread_cond_t *)c->impl, (pthread_mutex_t *)m->impl); }
int plat_cond_timedwait(plat_cond *c, plat_mutex *m, double seconds) {
    struct timeval tv;
    struct timespec ts;
    double end;
    gettimeofday(&tv, NULL);
    end = (double)tv.tv_sec + tv.tv_usec / 1e6 + (seconds > 0 ? seconds : 0);
    ts.tv_sec = (time_t)end;
    ts.tv_nsec = (long)((end - (double)ts.tv_sec) * 1e9);
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait((pthread_cond_t *)c->impl, (pthread_mutex_t *)m->impl, &ts) == ETIMEDOUT ? 1 : 0;
}
void plat_cond_signal(plat_cond *c) { pthread_cond_signal((pthread_cond_t *)c->impl); }
void plat_cond_broadcast(plat_cond *c) { pthread_cond_broadcast((pthread_cond_t *)c->impl); }

typedef struct { void (*fn)(void *); void *arg; } thr_start;
static void *thr_tramp(void *p) {
    thr_start s = *(thr_start *)p;
    free(p);
    s.fn(s.arg);
    return NULL;
}
int plat_thread_start(void (*fn)(void *), void *arg, size_t stack_size) {
    pthread_t t;
    pthread_attr_t a;
    thr_start *s = (thr_start *)malloc(sizeof *s);
    int rc;
    s->fn = fn; s->arg = arg;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (stack_size) pthread_attr_setstacksize(&a, stack_size);
    rc = pthread_create(&t, &a, thr_tramp, s);
    pthread_attr_destroy(&a);
    if (rc) { free(s); return -1; }
    return 0;
}
void plat_yield(void) { sched_yield(); }

double plat_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}
double plat_monotonic(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}
void plat_sleep(double seconds) {
    struct timespec ts, rem;
    if (seconds <= 0) { sched_yield(); return; }
    ts.tv_sec = (time_t)seconds;
    ts.tv_nsec = (long)((seconds - (double)ts.tv_sec) * 1e9);
    while (nanosleep(&ts, &rem) == -1 && errno == EINTR) ts = rem;
}
static void fill_tm(const struct tm *t, plat_tm *o) {
    o->year = t->tm_year + 1900; o->mon = t->tm_mon + 1; o->mday = t->tm_mday;
    o->hour = t->tm_hour; o->min = t->tm_min; o->sec = t->tm_sec;
    o->wday = t->tm_wday; o->yday = t->tm_yday + 1; o->isdst = t->tm_isdst;
    o->gmtoff = (long)t->tm_gmtoff;
}
int plat_localtime(double t, plat_tm *out) {
    time_t tt = (time_t)floor(t);
    struct tm tm;
    if (!localtime_r(&tt, &tm)) return -1;
    fill_tm(&tm, out);
    return 0;
}
int plat_gmtime(double t, plat_tm *out) {
    time_t tt = (time_t)floor(t);
    struct tm tm;
    if (!gmtime_r(&tt, &tm)) return -1;
    fill_tm(&tm, out);
    return 0;
}
double plat_mktime_local(const plat_tm *t) {
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = t->year - 1900; tm.tm_mon = t->mon - 1; tm.tm_mday = t->mday;
    tm.tm_hour = t->hour; tm.tm_min = t->min; tm.tm_sec = t->sec; tm.tm_isdst = -1;
    return (double)mktime(&tm);
}

FILE *plat_fopen(const char *path, const char *mode) { return fopen(path, mode); }
int plat_exists(const char *path) { struct stat st; return stat(path, &st) == 0; }
int plat_isdir(const char *path) { struct stat st; return stat(path, &st) == 0 && S_ISDIR(st.st_mode); }
int plat_isfile(const char *path) { struct stat st; return stat(path, &st) == 0 && S_ISREG(st.st_mode); }
int64_t plat_filesize(const char *path) { struct stat st; return stat(path, &st) == 0 ? (int64_t)st.st_size : -1; }
double plat_mtime(const char *path) { struct stat st; return stat(path, &st) == 0 ? (double)st.st_mtime : -1; }
int plat_mkdir(const char *path) { return (mkdir(path, 0777) == 0 || errno == EEXIST) ? 0 : -1; }
int plat_remove(const char *path) { return remove(path) == 0 ? 0 : -1; }
int plat_rename(const char *from, const char *to) { return rename(from, to) == 0 ? 0 : -1; }
char *plat_getcwd(void) {
    char buf[8192];
    if (!getcwd(buf, sizeof buf)) return p_strdup(".");
    return p_strdup(buf);
}
int plat_chdir(const char *path) { return chdir(path) == 0 ? 0 : -1; }
char **plat_listdir(const char *path, int *n) {
    DIR *d = opendir(path);
    struct dirent *e;
    int cnt = 0, cap = 16;
    char **out;
    if (!d) { *n = 0; return NULL; }
    out = (char **)malloc(sizeof(char *) * cap);
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (cnt == cap) { cap *= 2; out = (char **)realloc(out, sizeof(char *) * cap); }
        out[cnt++] = p_strdup(e->d_name);
    }
    closedir(d);
    qsort(out, cnt, sizeof(char *), cmp_names);
    *n = cnt;
    return out;
}
char *plat_realpath(const char *path) {
    char *abs, *r;
    if (path[0] == '/') abs = p_strdup(path);
    else {
        char *cwd = plat_getcwd();
        size_t a = strlen(cwd), b = strlen(path);
        abs = (char *)malloc(a + b + 2);
        memcpy(abs, cwd, a);
        abs[a] = '/';
        memcpy(abs + a + 1, path, b + 1);
        free(cwd);
    }
    r = normalise_abs(abs);
    free(abs);
    {   /* resolve symlinks when the path exists */
        char buf[8192];
        if (realpath(r, buf)) { free(r); r = p_strdup(buf); }
    }
    return r;
}
char *plat_exe_path(void) {
#ifdef __APPLE__
    char buf[8192];
    uint32_t sz = sizeof buf;
    char real[8192];
    if (_NSGetExecutablePath(buf, &sz) != 0) return NULL;
    if (realpath(buf, real)) return p_strdup(real);
    return p_strdup(buf);
#else
    char buf[8192];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return NULL;
    buf[n] = 0;
    return p_strdup(buf);
#endif
}
char *plat_temp_override;
char *plat_temp_dir(void) {
    const char *t = plat_temp_override ? plat_temp_override : getenv("TMPDIR");
    char *r;
    size_t l;
    if (!t || !*t) t = plat_isdir("/tmp") ? "/tmp" : "/data/local/tmp";   /* Android has no /tmp */
    r = p_strdup(t);
    l = strlen(r);
    if (l > 1 && r[l - 1] == '/') r[l - 1] = 0;
    return r;
}
int plat_chmod_exec(const char *path) { return chmod(path, 0755); }

const char *plat_getenv(const char *name) { return getenv(name); }
char *plat_getenv_dup(const char *name) { const char *v = getenv(name); return v ? p_strdup(v) : NULL; }
int plat_setenv(const char *name, const char *value) { return setenv(name, value, 1); }
int plat_pid(void) { return (int)getpid(); }
char *plat_hostname(void) {
    char buf[256];
    if (gethostname(buf, sizeof buf) != 0) return p_strdup("localhost");
    buf[255] = 0;
    return p_strdup(buf);
}
char *plat_username(void) {
    const char *u = getenv("USER");
    if (!u || !*u) {
        struct passwd *pw = getpwuid(getuid());
        if (pw && pw->pw_name) u = pw->pw_name;
    }
    return p_strdup(u ? u : "");
}
int plat_isatty(int fd) { return isatty(fd); }
void plat_console_init(void) { signal(SIGPIPE, SIG_IGN); }
int plat_cpu_count(void) { long n = sysconf(_SC_NPROCESSORS_ONLN); return n > 0 ? (int)n : 1; }
char **plat_utf8_argv(int argc, char **argv) { (void)argc; return argv; }

/* ── processes ── */
static int set_nonblock(int fd) { int fl = fcntl(fd, F_GETFL, 0); return fcntl(fd, F_SETFL, fl | O_NONBLOCK); }
static void set_cloexec(int fd) { fcntl(fd, F_SETFD, FD_CLOEXEC); }

static pid_t spawn_child(const char *const *argv, const char *shell_cmd, int in_fd, int out_fd, int err_fd, int new_group) {
#ifdef WAKA_NO_PROCESSES
    /* iOS apps may not start other programs */
    (void)argv; (void)shell_cmd; (void)in_fd; (void)out_fd; (void)err_fd; (void)new_group;
    errno = ENOSYS;
    return -1;
#else
    pid_t pid = fork();
    if (pid == 0) {
        if (new_group) setpgid(0, 0);
        signal(SIGPIPE, SIG_DFL);
        dup2(in_fd, 0);
        dup2(out_fd, 1);
        if (err_fd >= 0) dup2(err_fd, 2);
        if (shell_cmd) {
            /* Android has no /bin/sh */
            const char *sh = access("/bin/sh", X_OK) == 0 ? "/bin/sh" : "/system/bin/sh";
            execl(sh, "sh", "-c", shell_cmd, (char *)NULL);
        } else {
            execvp(argv[0], (char *const *)argv);
        }
        _exit(127);
    }
    return pid;
#endif
}

int plat_run(const char *const *argv, const char *shell_cmd, const char *input, size_t inlen,
             double timeout, size_t max_out, int inherit_stderr, plat_proc_result *res) {
    int pin[2], pout[2], perr[2] = { -1, -1 };
    pid_t pid;
    char *ob = NULL, *eb = NULL;
    size_t ol = 0, oc = 0, el = 0, ec = 0, inoff = 0;
    double deadline = timeout > 0 ? plat_monotonic() + timeout : 0;
    int status = 0, done_out = 0, done_err = 0, done_in = 0, timed_out = 0;
    memset(res, 0, sizeof *res);
    if (pipe(pin) || pipe(pout)) { res->status = -1; res->out = p_strdup(""); res->err = p_strdup("pipe failed"); return -1; }
    if (!inherit_stderr && pipe(perr)) { res->status = -1; res->out = p_strdup(""); res->err = p_strdup("pipe failed"); return -1; }
    set_cloexec(pin[1]); set_cloexec(pout[0]);
    if (perr[0] >= 0) set_cloexec(perr[0]);
    pid = spawn_child(argv, shell_cmd, pin[0], pout[1], inherit_stderr ? -1 : perr[1], 1);
    close(pin[0]); close(pout[1]);
    if (perr[1] >= 0) close(perr[1]);
    if (pid < 0) {
        close(pin[1]); close(pout[0]);
        if (perr[0] >= 0) close(perr[0]);
        const char *why = errno == ENOSYS ? "starting programs is not supported on this platform" : "fork failed";
        res->status = -1; res->out = p_strdup(""); res->err = p_strdup(why); res->errlen = strlen(why);
        return -1;
    }
    set_nonblock(pin[1]); set_nonblock(pout[0]);
    if (perr[0] >= 0) set_nonblock(perr[0]); else done_err = 1;
    if (!input || inlen == 0) { close(pin[1]); done_in = 1; }
    while (!done_out || !done_err) {
        struct pollfd fds[3];
        int nf = 0, ms = -1, pr, i;
        if (!done_out) { fds[nf].fd = pout[0]; fds[nf].events = POLLIN; nf++; }
        if (!done_err) { fds[nf].fd = perr[0]; fds[nf].events = POLLIN; nf++; }
        if (!done_in) { fds[nf].fd = pin[1]; fds[nf].events = POLLOUT; nf++; }
        if (deadline) {
            double left = deadline - plat_monotonic();
            if (left <= 0) { timed_out = 1; break; }
            ms = (int)(left * 1000) + 1;
        }
        pr = poll(fds, nf, ms);
        if (pr < 0) { if (errno == EINTR) continue; break; }
        for (i = 0; i < nf; i++) {
            if (!fds[i].revents) continue;
            if (fds[i].fd == pin[1]) {
                ssize_t w = write(pin[1], input + inoff, inlen - inoff);
                if (w > 0) inoff += (size_t)w;
                if (w < 0 && errno != EAGAIN) inoff = inlen;
                if (inoff >= inlen || (fds[i].revents & (POLLERR | POLLHUP))) { close(pin[1]); done_in = 1; }
            } else {
                char tmp[16384];
                ssize_t r = read(fds[i].fd, tmp, sizeof tmp);
                int is_out = fds[i].fd == pout[0];
                if (r > 0) {
                    char **b = is_out ? &ob : &eb;
                    size_t *l = is_out ? &ol : &el, *c = is_out ? &oc : &ec, take = (size_t)r;
                    if (max_out && *l + take > max_out) take = max_out > *l ? max_out - *l : 0;
                    if (*l + take + 1 > *c) { *c = (*l + take + 1) * 2; *b = (char *)realloc(*b, *c); }
                    memcpy(*b + *l, tmp, take);
                    *l += take;
                } else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
                    if (is_out) done_out = 1; else done_err = 1;
                }
            }
        }
    }
    if (timed_out) { kill(-pid, SIGKILL); kill(pid, SIGKILL); }
    if (!done_in) close(pin[1]);
    close(pout[0]);
    if (perr[0] >= 0) close(perr[0]);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (timed_out) res->status = 124;
    else if (WIFEXITED(status)) res->status = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) res->status = 128 + WTERMSIG(status);
    else res->status = -1;
    res->timed_out = timed_out;
    if (!ob) ob = (char *)malloc(1);
    ob[ol] = 0;
    if (!eb) eb = (char *)malloc(1);
    eb[el] = 0;
    res->out = ob; res->outlen = ol;
    res->err = eb; res->errlen = el;
    return 0;
}

char *plat_which(const char *prog) {
    const char *path = getenv("PATH");
    char buf[8192];
    if (strchr(prog, '/')) return access(prog, X_OK) == 0 ? p_strdup(prog) : NULL;
    if (!path) path = "/usr/bin:/bin";
    while (*path) {
        const char *e = strchr(path, ':');
        size_t n = e ? (size_t)(e - path) : strlen(path);
        if (n && n + strlen(prog) + 2 < sizeof buf) {
            memcpy(buf, path, n);
            buf[n] = '/';
            strcpy(buf + n + 1, prog);
            if (access(buf, X_OK) == 0 && plat_isfile(buf)) return p_strdup(buf);
        }
        if (!e) break;
        path = e + 1;
    }
    return NULL;
}

struct plat_child { pid_t pid; int in_w, out_r; char *buf; size_t len, cap; int dead; };
plat_child *plat_child_spawn(const char *const *argv, int inherit_stderr) {
    int pin[2], pout[2], nul = -1;
    pid_t pid;
    plat_child *c;
    if (pipe(pin)) return NULL;
    if (pipe(pout)) { close(pin[0]); close(pin[1]); return NULL; }
    set_cloexec(pin[1]); set_cloexec(pout[0]);
    if (!inherit_stderr) nul = open("/dev/null", O_WRONLY);
    pid = spawn_child(argv, NULL, pin[0], pout[1], nul, 1);
    close(pin[0]); close(pout[1]);
    if (nul >= 0) close(nul);
    if (pid < 0) { close(pin[1]); close(pout[0]); return NULL; }
    c = (plat_child *)calloc(1, sizeof *c);
    c->pid = pid; c->in_w = pin[1]; c->out_r = pout[0];
    return c;
}
int plat_child_write(plat_child *c, const void *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(c->in_w, (const char *)data + off, len - off);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        off += (size_t)w;
    }
    return 0;
}
char *plat_child_readline(plat_child *c, double timeout, size_t *len) {
    double deadline = timeout > 0 ? plat_monotonic() + timeout : 0;
    for (;;) {
        size_t i;
        struct pollfd pf;
        int ms = -1, pr;
        ssize_t r;
        for (i = 0; i < c->len; i++) {
            if (c->buf[i] == '\n') {
                char *line = (char *)malloc(i + 1);
                memcpy(line, c->buf, i);
                line[i] = 0;
                memmove(c->buf, c->buf + i + 1, c->len - i - 1);
                c->len -= i + 1;
                if (len) *len = i;
                return line;
            }
        }
        if (deadline) {
            double left = deadline - plat_monotonic();
            if (left <= 0) return NULL;
            ms = (int)(left * 1000) + 1;
        }
        pf.fd = c->out_r; pf.events = POLLIN; pf.revents = 0;
        pr = poll(&pf, 1, ms);
        if (pr < 0) { if (errno == EINTR) continue; return NULL; }
        if (pr == 0) return NULL;
        if (c->len + 16385 > c->cap) { c->cap = (c->len + 16385) * 2; c->buf = (char *)realloc(c->buf, c->cap); }
        r = read(c->out_r, c->buf + c->len, 16384);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; return NULL; }
        c->len += (size_t)r;
    }
}
int plat_child_alive(plat_child *c) {
    int st;
    if (c->dead) return 0;
    if (waitpid(c->pid, &st, WNOHANG) == c->pid) { c->dead = 1; return 0; }
    return 1;
}
void plat_child_kill(plat_child *c) {
    if (c->dead) return;
    kill(-c->pid, SIGKILL);
    kill(c->pid, SIGKILL);
}
void plat_child_free(plat_child *c) {
    int st;
    if (!c) return;
    close(c->in_w);
    close(c->out_r);
    if (!c->dead) {
        double end = plat_monotonic() + 0.5;
        while (plat_monotonic() < end) {
            if (waitpid(c->pid, &st, WNOHANG) == c->pid) { c->dead = 1; break; }
            plat_sleep(0.01);
        }
        if (!c->dead) { plat_child_kill(c); waitpid(c->pid, &st, 0); }
    }
    free(c->buf);
    free(c);
}

void *plat_dlopen(const char *path) { return dlopen(path, RTLD_NOW | RTLD_GLOBAL); }
void *plat_dlsym(void *lib, const char *name) { return dlsym(lib ? lib : RTLD_DEFAULT, name); }
const char *plat_dlerror(void) { const char *e = dlerror(); return e ? e : "unknown dlopen error"; }

void plat_random_bytes(void *buf, size_t n) {
#if defined(__APPLE__)
    arc4random_buf(buf, n);
#else
    unsigned char *p = (unsigned char *)buf;
    size_t got = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        while (got < n) {
            ssize_t r = read(fd, p + got, n - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
    }
    while (got < n) { p[got++] = (unsigned char)(rand() ^ (int)(plat_monotonic() * 1e6)); }
#endif
}

int plat_net_init(void) { return 0; }
#define CLOSESOCK close
#endif

/* ═════════════════════════ shared socket code ═══════════════════════════ */
void plat_sock_close(plat_sock s) { if (s != PLAT_BADSOCK) CLOSESOCK((int)s); }

plat_sock plat_tcp_listen(const char *host, int port, char *err, size_t errlen) {
    struct addrinfo hints, *res = NULL, *ai;
    char portstr[16];
    plat_sock s = PLAT_BADSOCK;
    int rc;
    plat_net_init();
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    snprintf(portstr, sizeof portstr, "%d", port);
    rc = getaddrinfo(host && *host ? host : NULL, portstr, &hints, &res);
    if (rc != 0) { snprintf(err, errlen, "cannot resolve %s", host ? host : ""); return PLAT_BADSOCK; }
    for (ai = res; ai; ai = ai->ai_next) {
        int one = 1;
        s = (plat_sock)socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == PLAT_BADSOCK || (int)s < 0) { s = PLAT_BADSOCK; continue; }
        setsockopt((int)s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
        if (bind((int)s, ai->ai_addr, (int)ai->ai_addrlen) == 0 && listen((int)s, 64) == 0) break;
        CLOSESOCK((int)s);
        s = PLAT_BADSOCK;
    }
    freeaddrinfo(res);
    if (s == PLAT_BADSOCK) snprintf(err, errlen, "cannot listen on %s:%d (port in use?)", host ? host : "", port);
    return s;
}

plat_sock plat_tcp_accept(plat_sock s, char *addr, size_t addrlen) {
    struct sockaddr_storage ss;
#ifdef _WIN32
    int sl = sizeof ss;
#else
    socklen_t sl = sizeof ss;
#endif
    plat_sock c = (plat_sock)accept((int)s, (struct sockaddr *)&ss, &sl);
    if ((int)c < 0) return PLAT_BADSOCK;
    if (addr && addrlen) {
        addr[0] = 0;
        getnameinfo((struct sockaddr *)&ss, sl, addr, (int)addrlen, NULL, 0, NI_NUMERICHOST);
    }
    return c;
}

int plat_tcp_port(plat_sock s) {
    struct sockaddr_storage ss;
#ifdef _WIN32
    int sl = sizeof ss;
#else
    socklen_t sl = sizeof ss;
#endif
    if (getsockname((int)s, (struct sockaddr *)&ss, &sl) != 0) return -1;
    if (ss.ss_family == AF_INET) return ntohs(((struct sockaddr_in *)&ss)->sin_port);
    if (ss.ss_family == AF_INET6) return ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
    return -1;
}

plat_sock plat_tcp_connect(const char *host, int port, double timeout, char *err, size_t errlen) {
    struct addrinfo hints, *res = NULL, *ai;
    char portstr[16];
    plat_sock s = PLAT_BADSOCK;
    (void)timeout;
    plat_net_init();
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portstr, sizeof portstr, "%d", port);
    if (getaddrinfo(host, portstr, &hints, &res) != 0) { snprintf(err, errlen, "cannot resolve host %s", host); return PLAT_BADSOCK; }
    for (ai = res; ai; ai = ai->ai_next) {
        s = (plat_sock)socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if ((int)s < 0) { s = PLAT_BADSOCK; continue; }
#ifdef SO_NOSIGPIPE
        { int one = 1; setsockopt((int)s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }   /* a closed peer must not kill an embedding app */
#endif
        if (connect((int)s, ai->ai_addr, (int)ai->ai_addrlen) == 0) break;
        CLOSESOCK((int)s);
        s = PLAT_BADSOCK;
    }
    freeaddrinfo(res);
    if (s == PLAT_BADSOCK) snprintf(err, errlen, "cannot connect to %s:%d", host, port);
    return s;
}

long plat_sock_recv(plat_sock s, void *buf, size_t n, double timeout) {
    if (timeout > 0) {
        fd_set rf;
        struct timeval tv;
        int r;
        FD_ZERO(&rf);
        FD_SET((int)s, &rf);
        tv.tv_sec = (long)timeout;
        tv.tv_usec = (long)((timeout - (double)tv.tv_sec) * 1e6);
        r = select((int)s + 1, &rf, NULL, NULL, &tv);
        if (r <= 0) return -1;
    }
    {
        long r = (long)recv((int)s, (char *)buf, (int)n, 0);
        return r < 0 ? -1 : r;
    }
}

int plat_sock_send_all(plat_sock s, const void *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
#if defined(MSG_NOSIGNAL)
        long w = (long)send((int)s, (const char *)buf + off, (int)(n - off), MSG_NOSIGNAL);
#else
        long w = (long)send((int)s, (const char *)buf + off, (int)(n - off), 0);
#endif
        if (w <= 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

PLAT_NOINLINE void *plat_alloc_stack_hint(void) {
    volatile char c = 0;
    void *volatile p = (void *)&c;
    return p;
}

void plat_proc_result_free(plat_proc_result *r) {
    free(r->out);
    free(r->err);
    r->out = r->err = NULL;
}
