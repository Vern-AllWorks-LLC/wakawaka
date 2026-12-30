/* plat.h — operating-system abstraction for WakaWaka (POSIX + Win32).
 * Everything above this layer is plain C99. All paths and strings are UTF-8. */
#ifndef WAKA_PLAT_H
#define WAKA_PLAT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE && !TARGET_OS_MACCATALYST
#define WAKA_NO_PROCESSES 1   /* iOS, iPadOS, tvOS, watchOS, visionOS: no fork/exec */
#endif
#endif

#ifdef _WIN32
#  define PLAT_WINDOWS 1
#  define PLAT_NAME "windows"
#elif defined(__APPLE__)
#  define PLAT_MACOS 1
#  define PLAT_NAME "macos"
#else
#  define PLAT_LINUX 1
#  define PLAT_NAME "linux"
#endif

#if defined(_MSC_VER)
#  define PLAT_NOINLINE __declspec(noinline)
#  define PLAT_NORETURN __declspec(noreturn)
#  define PLAT_TLS __declspec(thread)
#else
#  define PLAT_NOINLINE __attribute__((noinline))
#  define PLAT_NORETURN __attribute__((noreturn))
#  define PLAT_TLS __thread
#endif

/* ── threads & synchronisation ─────────────────────────────────────────── */
typedef struct plat_mutex { void *impl; } plat_mutex;
typedef struct plat_cond  { void *impl; } plat_cond;

void plat_mutex_init(plat_mutex *m);
void plat_mutex_destroy(plat_mutex *m);
void plat_mutex_lock(plat_mutex *m);
void plat_mutex_unlock(plat_mutex *m);
void plat_cond_init(plat_cond *c);
void plat_cond_destroy(plat_cond *c);
void plat_cond_wait(plat_cond *c, plat_mutex *m);
/* returns 0 if signalled, 1 on timeout */
int  plat_cond_timedwait(plat_cond *c, plat_mutex *m, double seconds);
void plat_cond_signal(plat_cond *c);
void plat_cond_broadcast(plat_cond *c);

/* Start a detached thread with the given stack size (0 = default). Returns 0 on success. */
int  plat_thread_start(void (*fn)(void *), void *arg, size_t stack_size);
void plat_yield(void);

/* ── time ──────────────────────────────────────────────────────────────── */
double plat_time(void);        /* wall clock, seconds since the Unix epoch */
double plat_monotonic(void);   /* monotonic seconds */
void   plat_sleep(double seconds);
/* local time broken down; returns 0 on success */
typedef struct plat_tm { int year, mon, mday, hour, min, sec, wday, yday, isdst; long gmtoff; } plat_tm;
int    plat_localtime(double t, plat_tm *out);
int    plat_gmtime(double t, plat_tm *out);
double plat_mktime_local(const plat_tm *tm);

/* ── filesystem ────────────────────────────────────────────────────────── */
FILE  *plat_fopen(const char *path, const char *mode);
int    plat_exists(const char *path);
int    plat_isdir(const char *path);
int    plat_isfile(const char *path);
int64_t plat_filesize(const char *path);
double plat_mtime(const char *path);
int    plat_mkdir(const char *path);       /* single level; 0 ok or already exists */
int    plat_mkdirs(const char *path);      /* like mkdir -p */
int    plat_remove(const char *path);      /* file or empty dir */
int    plat_rename(const char *from, const char *to);
char  *plat_getcwd(void);                  /* malloc'd */
int    plat_chdir(const char *path);
/* malloc'd array of malloc'd names (no . or ..), sorted; *n set. NULL on error */
char **plat_listdir(const char *path, int *n);
char  *plat_realpath(const char *path);    /* malloc'd absolute normalised path; works for non-existent leaf */
char  *plat_exe_path(void);                /* malloc'd path of the running executable */
char  *plat_temp_dir(void);                /* malloc'd */
extern char *plat_temp_override;          /* embedding: the app's cache directory (Android apps have no TMPDIR) */
int    plat_is_abs(const char *path);
extern const char PLAT_SEP;                /* '/' or '\\' */
/* read whole file; malloc'd, NUL-terminated; NULL on error */
char  *plat_read_file(const char *path, size_t *len);
int    plat_write_file(const char *path, const void *data, size_t len, int append);
int    plat_chmod_exec(const char *path);

/* ── environment / process info ────────────────────────────────────────── */
const char *plat_getenv(const char *name);   /* returned string valid until next call on same thread is not guaranteed: copy it */
char  *plat_getenv_dup(const char *name);    /* malloc'd or NULL */
int    plat_setenv(const char *name, const char *value);
int    plat_pid(void);
char  *plat_hostname(void);                  /* malloc'd */
char  *plat_username(void);                  /* malloc'd */
int    plat_isatty(int fd);
void   plat_console_init(void);              /* UTF-8 + ANSI on Windows */
int    plat_cpu_count(void);
char **plat_utf8_argv(int argc, char **argv);/* on Windows rebuild argv as UTF-8 */

/* ── child processes ───────────────────────────────────────────────────── */
typedef struct plat_proc_result {
    int    status;      /* exit code, or 128+signal, -1 if could not start */
    int    timed_out;
    char  *out; size_t outlen;   /* malloc'd, NUL-terminated */
    char  *err; size_t errlen;   /* malloc'd, NUL-terminated (empty if merged) */
} plat_proc_result;
/* Run argv (argv[0] looked up on PATH) or, when shell_cmd != NULL, run it via the system shell.
   input may be NULL. timeout <= 0 means no limit. max_out caps captured bytes (0 = unlimited).
   inherit_stderr: if nonzero stderr goes to our stderr instead of being captured. */
int  plat_run(const char *const *argv, const char *shell_cmd, const char *input, size_t inlen,
              double timeout, size_t max_out, int inherit_stderr, plat_proc_result *res);
void plat_proc_result_free(plat_proc_result *r);
char *plat_which(const char *prog);          /* malloc'd full path or NULL */

/* persistent child with stdin/stdout pipes (for language bridges and agent sessions) */
typedef struct plat_child plat_child;
plat_child *plat_child_spawn(const char *const *argv, int inherit_stderr);
int    plat_child_write(plat_child *c, const void *data, size_t len);
/* read one line (without the newline) into malloc'd buffer; NULL on EOF/timeout. timeout<=0 = forever */
char  *plat_child_readline(plat_child *c, double timeout, size_t *len);
int    plat_child_alive(plat_child *c);
void   plat_child_kill(plat_child *c);
void   plat_child_free(plat_child *c);

/* ── dynamic libraries ─────────────────────────────────────────────────── */
void *plat_dlopen(const char *path);
void *plat_dlsym(void *lib, const char *name);
const char *plat_dlerror(void);

/* ── randomness ────────────────────────────────────────────────────────── */
void plat_random_bytes(void *buf, size_t n);

/* ── sockets (TCP) ─────────────────────────────────────────────────────── */
typedef intptr_t plat_sock;
#define PLAT_BADSOCK ((plat_sock)-1)
int       plat_net_init(void);
plat_sock plat_tcp_listen(const char *host, int port, char *err, size_t errlen);
plat_sock plat_tcp_accept(plat_sock s, char *addr, size_t addrlen);
plat_sock plat_tcp_connect(const char *host, int port, double timeout, char *err, size_t errlen);
long      plat_sock_recv(plat_sock s, void *buf, size_t n, double timeout); /* -1 err/timeout, 0 eof */
int       plat_sock_send_all(plat_sock s, const void *buf, size_t n);
void      plat_sock_close(plat_sock s);
int       plat_tcp_port(plat_sock s);   /* bound port */

/* ── misc ──────────────────────────────────────────────────────────────── */
void *plat_alloc_stack_hint(void);  /* address of a local (approximate current sp) */

#endif
