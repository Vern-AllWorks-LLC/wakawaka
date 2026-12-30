/*
 * libwaka — embed the WakaWaka interpreter in an application.
 *
 * Copyright (c) 2025-2026 Vern AllWorks LLC (vernallworks.com). MIT License.
 *
 * Works on Linux, macOS, Windows, Android and iOS. Code runs on an internal
 * interpreter thread with a large stack; every function here may be called
 * from any thread and blocks until the request is done. Calls are serialized.
 *
 * Results are JSON strings allocated by the library: release them with
 * waka_string_free(). Strings you return to the library (host functions, HTTP
 * responses) must be allocated with malloc/strdup; the library frees them.
 *
 *   waka_config cfg;
 *   waka_config_init(&cfg);              // sandboxed by default
 *   waka_vm *vm = waka_new(&cfg);
 *   char *r = waka_eval(vm, "let x = 6 * 7; x", 0);
 *   // {"ok":true,"value":"42","value_json":42,"stdout":"","stderr":"",...}
 *   waka_string_free(r);
 *   waka_free(vm);
 */
#ifndef LIBWAKA_H
#define LIBWAKA_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32) && defined(LIBWAKA_SHARED)
#  ifdef LIBWAKA_BUILD
#    define WAKA_API __declspec(dllexport)
#  else
#    define WAKA_API __declspec(dllimport)
#  endif
#elif defined(__GNUC__) || defined(__clang__)
#  define WAKA_API __attribute__((visibility("default")))
#else
#  define WAKA_API
#endif

#define WAKA_API_VERSION 1

typedef struct waka_vm waka_vm;

typedef struct waka_config {
    /* 1 (default): no shell, network, foreign-function interop or environment
     * variables, and file access only to read_dirs / write_dirs and the temp
     * directory. Grant capabilities one by one with the allow_* fields. */
    int sandbox;
    int allow_net, allow_shell, allow_ffi, allow_env;
    const char *const *read_dirs;  int n_read_dirs;   /* readable (and listable) directories */
    const char *const *write_dirs; int n_write_dirs;  /* writable directories (also readable) */
    double timeout;        /* default seconds per waka_eval; 0 = none */
    size_t max_memory;     /* bytes of interpreter heap (process-wide); 0 = none */
    size_t max_output;     /* bytes of captured stdout/stderr per call; 0 = none */
    long long max_steps;   /* evaluation steps per call; 0 = none */
    unsigned long long seed;  int has_seed;   /* deterministic rand() */
    const char *temp_dir;  /* os.tempDir() and scratch space, process-wide. Android apps: pass
                              Context.getCacheDir() (they have no TMPDIR). NULL = TMPDIR or /tmp */
} waka_config;

/* Fill *cfg with the defaults (sandbox on, no limits). */
WAKA_API void waka_config_init(waka_config *cfg);

/* Create an interpreter session. State (variables, functions, imports) persists
 * across waka_eval calls. Returns NULL on failure. */
WAKA_API waka_vm *waka_new(const waka_config *cfg);
WAKA_API void waka_free(waka_vm *vm);

/* Discard all state of the session; registered host functions are kept. */
WAKA_API int waka_reset(waka_vm *vm);

/* Run code in the session. timeout: seconds, 0 = the config default.
 * Returns JSON:
 *   {"ok":bool, "value":repr|null, "value_json":<JSON>|null, "stdout":"...", "stderr":"...",
 *    "error":{"kind","message","file","line","col","source","stack"}|null,
 *    "duration_ms":n, "truncated":bool}
 * value_json is the result as JSON when it is representable (numbers, strings,
 * bools, none, lists, maps). */
WAKA_API char *waka_eval(waka_vm *vm, const char *code, double timeout);
WAKA_API char *waka_eval_named(waka_vm *vm, const char *code, const char *name, double timeout);

/* Static diagnostics without running: {"ok":bool,"errors":n,"warnings":n,"diagnostics":[...]} */
WAKA_API char *waka_check(const char *code);
/* Format code: {"ok":true,"code":"..."} or {"ok":false,"error":{...}} */
WAKA_API char *waka_format(const char *code);

/* Stop the code currently running in vm (callable from any thread). The run
 * ends with an error of kind "interrupted". */
WAKA_API void waka_interrupt(waka_vm *vm);

/* Live output while code runs (stream 0 = stdout, 1 = stderr). Output is still
 * captured into the result JSON. Called on the interpreter thread. */
typedef void (*waka_output_fn)(void *user, int stream, const char *data, size_t len);
WAKA_API void waka_set_output_handler(waka_vm *vm, waka_output_fn fn, void *user);

/* Expose a host function to WakaWaka code as a global named `name`.
 * args_json is a JSON array of the positional arguments; keyword arguments are
 * appended as one final JSON object. Return a malloc'd JSON string (the result;
 * NULL means none), or set *is_error = 1 and return a malloc'd error message.
 * Called on the interpreter thread; it must not call back into libwaka. */
typedef char *(*waka_host_fn)(void *user, const char *args_json, int *is_error);
WAKA_API int waka_register_function(waka_vm *vm, const char *name, waka_host_fn fn, void *user);

/* HTTP transport supplied by the application, used for every http:// and
 * https:// request (http module, ai module) instead of the built-in socket /
 * libcurl / curl paths. Needed on iOS and inside Android apps, where neither
 * libcurl nor the curl program exists. Process-wide; pass NULL to remove.
 * Return 0 on success (any HTTP status), non-zero on transport failure with
 * resp->error set. */
typedef struct waka_http_request {
    const char *method;
    const char *url;
    const char *const *headers;  int n_headers;   /* "Name: value" */
    const char *body;  size_t body_len;            /* body may be NULL */
    double timeout;                                /* seconds */
} waka_http_request;
typedef struct waka_http_response {
    int status;
    char *headers;      /* malloc'd "Name: value\n" lines, or NULL */
    char *body;         /* malloc'd, body_len bytes, or NULL */
    size_t body_len;
    char *error;        /* malloc'd message when the request failed, or NULL */
} waka_http_response;
typedef int (*waka_http_fn)(void *user, const waka_http_request *req, waka_http_response *resp);
WAKA_API void waka_set_http_handler(waka_http_fn fn, void *user);

WAKA_API void waka_string_free(char *s);
WAKA_API const char *waka_version(void);

#ifdef __cplusplus
}
#endif
#endif
