/*
 * JNI glue between com.vernallworks.waka.Waka and libwaka.
 *
 * Copyright (c) 2025-2026 Vern AllWorks LLC (vernallworks.com). MIT License.
 *
 * Text crosses the boundary as UTF-8 byte arrays (not JNI "modified UTF-8"),
 * so every Unicode character survives. Callbacks run on interpreter threads,
 * which are attached to the JVM for the duration of the call.
 */
#include <jni.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "libwaka.h"

static char *dupstr(const char *s) {
    size_t n = strlen(s) + 1;
    char *d = (char *)malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

static JavaVM *jvm;
static jclass waka_cls, int_cls;
static jmethodID mid_host, mid_output, mid_http, mid_int_value;
static jobject http_transport;

typedef struct JVm {
    waka_vm *vm;
    jobject *refs;     /* host functions (global refs) */
    int nrefs;
    jobject listener;  /* output listener (global ref) */
} JVm;

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
    JNIEnv *env;
    jclass c;
    (void)reserved;
    jvm = vm;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
    c = (*env)->FindClass(env, "com/vernallworks/waka/Waka");
    if (!c) return JNI_ERR;
    waka_cls = (jclass)(*env)->NewGlobalRef(env, c);
    c = (*env)->FindClass(env, "java/lang/Integer");
    int_cls = (jclass)(*env)->NewGlobalRef(env, c);
    mid_int_value = (*env)->GetMethodID(env, int_cls, "intValue", "()I");
    mid_host = (*env)->GetStaticMethodID(env, waka_cls, "callHost", "(Lcom/vernallworks/waka/Waka$HostFunction;[B)[B");
    mid_output = (*env)->GetStaticMethodID(env, waka_cls, "callOutput", "(Lcom/vernallworks/waka/Waka$OutputListener;I[B)V");
    mid_http = (*env)->GetStaticMethodID(env, waka_cls, "callHttp",
                                         "(Lcom/vernallworks/waka/Waka$HttpTransport;[B[B[B[BD)[Ljava/lang/Object;");
    if (!mid_host || !mid_output || !mid_http || !mid_int_value) return JNI_ERR;
    return JNI_VERSION_1_6;
}

/* the JNIEnv of the current thread, attaching it when needed */
static JNIEnv *env_get(int *attached) {
    JNIEnv *env = NULL;
    *attached = 0;
    if ((*jvm)->GetEnv(jvm, (void **)&env, JNI_VERSION_1_6) == JNI_OK) return env;
#ifdef __ANDROID__
    if ((*jvm)->AttachCurrentThread(jvm, &env, NULL) != JNI_OK) return NULL;
#else
    if ((*jvm)->AttachCurrentThread(jvm, (void **)&env, NULL) != JNI_OK) return NULL;
#endif
    *attached = 1;
    return env;
}
static void env_put(int attached) {
    if (attached) (*jvm)->DetachCurrentThread(jvm);
}

static jbyteArray to_bytes(JNIEnv *env, const char *s, size_t n) {
    jbyteArray a = (*env)->NewByteArray(env, (jsize)n);
    if (a && n) (*env)->SetByteArrayRegion(env, a, 0, (jsize)n, (const jbyte *)s);
    return a;
}
static jbyteArray to_bytes_free(JNIEnv *env, char *s) {
    jbyteArray a = s ? to_bytes(env, s, strlen(s)) : NULL;
    waka_string_free(s);
    return a;
}
/* a NUL-terminated malloc'd copy of a Java byte[] */
static char *from_bytes(JNIEnv *env, jbyteArray a, size_t *len) {
    jsize n = a ? (*env)->GetArrayLength(env, a) : 0;
    char *s = (char *)malloc((size_t)n + 1);
    if (!s) return NULL;
    if (n) (*env)->GetByteArrayRegion(env, a, 0, n, (jbyte *)s);
    s[n] = 0;
    if (len) *len = (size_t)n;
    return s;
}
static char *from_string(JNIEnv *env, jstring js) {
    const char *u;
    char *s;
    if (!js) return NULL;
    u = (*env)->GetStringUTFChars(env, js, NULL);
    s = u ? dupstr(u) : NULL;
    if (u) (*env)->ReleaseStringUTFChars(env, js, u);
    return s;
}

/* ── callbacks from the interpreter ── */
static char *host_cb(void *user, const char *args, int *is_error) {
    int attached;
    JNIEnv *env = env_get(&attached);
    jbyteArray a, r;
    char *out = NULL;
    size_t n = 0;
    if (!env) { *is_error = 1; return dupstr("cannot attach to the Java VM"); }
    a = to_bytes(env, args, strlen(args));
    r = (jbyteArray)(*env)->CallStaticObjectMethod(env, waka_cls, mid_host, (jobject)user, a);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        *is_error = 1;
        out = dupstr("Java exception in host function");
    } else if (r) {
        char *raw = from_bytes(env, r, &n);
        if (raw && n && raw[0] == 2) { free(raw); out = NULL; }   /* none */
        else if (raw && n) {
            *is_error = raw[0] == 1;
            out = dupstr(raw + 1);
            free(raw);
        } else free(raw);
    }
    if (a) (*env)->DeleteLocalRef(env, a);
    if (r) (*env)->DeleteLocalRef(env, r);
    env_put(attached);
    return out;
}

static void output_cb(void *user, int stream, const char *data, size_t len) {
    int attached;
    JNIEnv *env = env_get(&attached);
    jbyteArray a;
    if (!env) return;
    a = to_bytes(env, data, len);
    (*env)->CallStaticVoidMethod(env, waka_cls, mid_output, (jobject)user, (jint)stream, a);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (a) (*env)->DeleteLocalRef(env, a);
    env_put(attached);
}

static int http_cb(void *user, const waka_http_request *rq, waka_http_response *rs) {
    int attached, i, rc = 0;
    JNIEnv *env = env_get(&attached);
    jbyteArray m, u, h, b = NULL;
    jobjectArray res;
    size_t hl = 0;
    char *hs;
    (void)user;
    if (!env) { rs->error = dupstr("cannot attach to the Java VM"); return 1; }
    for (i = 0; i < rq->n_headers; i++) hl += strlen(rq->headers[i]) + 1;
    hs = (char *)malloc(hl + 1);
    hs[0] = 0;
    for (i = 0, hl = 0; i < rq->n_headers; i++) {
        size_t l = strlen(rq->headers[i]);
        memcpy(hs + hl, rq->headers[i], l);
        hl += l;
        if (i + 1 < rq->n_headers) hs[hl++] = '\n';
    }
    hs[hl] = 0;
    m = to_bytes(env, rq->method, strlen(rq->method));
    u = to_bytes(env, rq->url, strlen(rq->url));
    h = to_bytes(env, hs, hl);
    free(hs);
    if (rq->body) b = to_bytes(env, rq->body, rq->body_len);
    res = (jobjectArray)(*env)->CallStaticObjectMethod(env, waka_cls, mid_http, http_transport, m, u, h, b, (jdouble)rq->timeout);
    if ((*env)->ExceptionCheck(env) || !res) {
        (*env)->ExceptionClear(env);
        rs->error = dupstr("Java exception in HTTP transport");
        rc = 1;
    } else {
        jobject st = (*env)->GetObjectArrayElement(env, res, 0);
        jbyteArray hv = (jbyteArray)(*env)->GetObjectArrayElement(env, res, 1);
        jbyteArray bv = (jbyteArray)(*env)->GetObjectArrayElement(env, res, 2);
        if (!st) {
            rs->error = from_bytes(env, hv, NULL);
            rc = 1;
        } else {
            rs->status = (*env)->CallIntMethod(env, st, mid_int_value);
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); rs->status = 0; }
            rs->headers = from_bytes(env, hv, NULL);
            rs->body = from_bytes(env, bv, &rs->body_len);
        }
        if (st) (*env)->DeleteLocalRef(env, st);
        if (hv) (*env)->DeleteLocalRef(env, hv);
        if (bv) (*env)->DeleteLocalRef(env, bv);
        (*env)->DeleteLocalRef(env, res);
    }
    (*env)->DeleteLocalRef(env, m);
    (*env)->DeleteLocalRef(env, u);
    (*env)->DeleteLocalRef(env, h);
    if (b) (*env)->DeleteLocalRef(env, b);
    env_put(attached);
    return rc;
}

/* ── native methods ── */
static char **dirs(JNIEnv *env, jobjectArray a, int *n) {
    char **v;
    int i;
    *n = a ? (int)(*env)->GetArrayLength(env, a) : 0;
    v = (char **)calloc((size_t)*n + 1, sizeof(char *));
    for (i = 0; i < *n; i++) {
        jstring s = (jstring)(*env)->GetObjectArrayElement(env, a, i);
        v[i] = from_string(env, s);
        (*env)->DeleteLocalRef(env, s);
    }
    return v;
}

JNIEXPORT jlong JNICALL Java_com_vernallworks_waka_Waka_nativeNew(JNIEnv *env, jclass cls,
        jboolean sandbox, jboolean net, jboolean shell, jboolean ffi, jboolean envv,
        jobjectArray read_dirs, jobjectArray write_dirs, jstring temp_dir, jdouble timeout,
        jlong max_memory, jlong max_output, jlong max_steps) {
    waka_config c;
    JVm *j;
    char **rd, **wd, *td;
    int nr, nw, i;
    (void)cls;
    waka_config_init(&c);
    c.sandbox = sandbox;
    c.allow_net = net;
    c.allow_shell = shell;
    c.allow_ffi = ffi;
    c.allow_env = envv;
    rd = dirs(env, read_dirs, &nr);
    wd = dirs(env, write_dirs, &nw);
    td = from_string(env, temp_dir);
    c.temp_dir = td;
    c.read_dirs = (const char *const *)rd; c.n_read_dirs = nr;
    c.write_dirs = (const char *const *)wd; c.n_write_dirs = nw;
    c.timeout = timeout;
    c.max_memory = (size_t)max_memory;
    c.max_output = (size_t)max_output;
    c.max_steps = (long long)max_steps;
    j = (JVm *)calloc(1, sizeof *j);
    j->vm = waka_new(&c);
    for (i = 0; i < nr; i++) free(rd[i]);
    for (i = 0; i < nw; i++) free(wd[i]);
    free(rd);
    free(wd);
    free(td);
    if (!j->vm) { free(j); return 0; }
    return (jlong)(intptr_t)j;
}

JNIEXPORT jbyteArray JNICALL Java_com_vernallworks_waka_Waka_nativeEval(JNIEnv *env, jclass cls, jlong h, jbyteArray code, jdouble timeout) {
    JVm *j = (JVm *)(intptr_t)h;
    char *src = from_bytes(env, code, NULL), *r;
    (void)cls;
    r = waka_eval(j->vm, src ? src : "", timeout);
    free(src);
    return to_bytes_free(env, r);
}

JNIEXPORT jint JNICALL Java_com_vernallworks_waka_Waka_nativeRegister(JNIEnv *env, jclass cls, jlong h, jstring name, jobject fn) {
    JVm *j = (JVm *)(intptr_t)h;
    char *n = from_string(env, name);
    jobject ref;
    int rc;
    (void)cls;
    if (!n || !fn) { free(n); return -1; }
    ref = (*env)->NewGlobalRef(env, fn);
    rc = waka_register_function(j->vm, n, host_cb, ref);
    free(n);
    if (rc != 0) { (*env)->DeleteGlobalRef(env, ref); return rc; }
    j->refs = (jobject *)realloc(j->refs, sizeof(jobject) * (size_t)(j->nrefs + 1));
    j->refs[j->nrefs++] = ref;
    return 0;
}

JNIEXPORT void JNICALL Java_com_vernallworks_waka_Waka_nativeSetOutput(JNIEnv *env, jclass cls, jlong h, jobject listener) {
    JVm *j = (JVm *)(intptr_t)h;
    jobject old = j->listener;
    (void)cls;
    if (listener) {
        j->listener = (*env)->NewGlobalRef(env, listener);
        waka_set_output_handler(j->vm, output_cb, j->listener);
    } else {
        j->listener = NULL;
        waka_set_output_handler(j->vm, NULL, NULL);
    }
    if (old) (*env)->DeleteGlobalRef(env, old);
}

JNIEXPORT void JNICALL Java_com_vernallworks_waka_Waka_nativeInterrupt(JNIEnv *env, jclass cls, jlong h) {
    (void)env; (void)cls;
    waka_interrupt(((JVm *)(intptr_t)h)->vm);
}

JNIEXPORT void JNICALL Java_com_vernallworks_waka_Waka_nativeReset(JNIEnv *env, jclass cls, jlong h) {
    (void)env; (void)cls;
    waka_reset(((JVm *)(intptr_t)h)->vm);
}

JNIEXPORT void JNICALL Java_com_vernallworks_waka_Waka_nativeFree(JNIEnv *env, jclass cls, jlong h) {
    JVm *j = (JVm *)(intptr_t)h;
    int i;
    (void)cls;
    waka_free(j->vm);
    for (i = 0; i < j->nrefs; i++) (*env)->DeleteGlobalRef(env, j->refs[i]);
    free(j->refs);
    if (j->listener) (*env)->DeleteGlobalRef(env, j->listener);
    free(j);
}

JNIEXPORT jbyteArray JNICALL Java_com_vernallworks_waka_Waka_nativeCheck(JNIEnv *env, jclass cls, jbyteArray code) {
    char *src = from_bytes(env, code, NULL);
    jbyteArray r;
    (void)cls;
    r = to_bytes_free(env, waka_check(src ? src : ""));
    free(src);
    return r;
}

JNIEXPORT jbyteArray JNICALL Java_com_vernallworks_waka_Waka_nativeFormat(JNIEnv *env, jclass cls, jbyteArray code) {
    char *src = from_bytes(env, code, NULL);
    jbyteArray r;
    (void)cls;
    r = to_bytes_free(env, waka_format(src ? src : ""));
    free(src);
    return r;
}

JNIEXPORT jstring JNICALL Java_com_vernallworks_waka_Waka_nativeVersion(JNIEnv *env, jclass cls) {
    (void)cls;
    return (*env)->NewStringUTF(env, waka_version());
}

JNIEXPORT void JNICALL Java_com_vernallworks_waka_Waka_nativeSetHttp(JNIEnv *env, jclass cls, jobject transport) {
    jobject old = http_transport;
    (void)cls;
    if (transport) {
        http_transport = (*env)->NewGlobalRef(env, transport);
        waka_set_http_handler(http_cb, NULL);
    } else {
        waka_set_http_handler(NULL, NULL);
        http_transport = NULL;
    }
    if (old) (*env)->DeleteGlobalRef(env, old);
}
