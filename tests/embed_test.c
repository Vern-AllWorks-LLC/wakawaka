/* Tests for the libwaka embedding API. Runs on desktop, Android (adb) and the iOS simulator. */
#if !defined(_WIN32) && !defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L
#endif
#include "libwaka.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif

static int pass, fail;

static void expect(const char *name, const char *json, const char *needle) {
    if (json && strstr(json, needle)) pass++;
    else {
        fail++;
        printf("FAIL %s: expected %s\n  got: %s\n", name, needle, json ? json : "(null)");
    }
}
static char *ev(waka_vm *vm, const char *code) { return waka_eval(vm, code, 10); }
static void check_eval(const char *name, waka_vm *vm, const char *code, const char *needle) {
    char *r = ev(vm, code);
    expect(name, r, needle);
    waka_string_free(r);
}

/* host functions */
static char *host_add(void *user, const char *args, int *is_error) {
    long a = 0, b = 0;
    char *out;
    (void)user;
    if (sscanf(args, "[%ld,%ld", &a, &b) != 2) { *is_error = 1; return strdup("expected two integers"); }
    out = (char *)malloc(64);
    snprintf(out, 64, "{\"sum\":%ld,\"args\":%s}", a + b, args);
    return out;
}
static char *host_fail(void *user, const char *args, int *is_error) {
    (void)user; (void)args;
    *is_error = 1;
    return strdup("battery too low");
}
static waka_vm *g_vm;
static char *host_reenter(void *user, const char *args, int *is_error) {
    char *r = waka_eval(g_vm, "1", 1);   /* must be refused, not deadlock */
    (void)user; (void)args; (void)is_error;
    return r;   /* the refusal JSON becomes the return value */
}

/* streaming output */
static char streamed[256];
static void on_output(void *user, int stream, const char *data, size_t len) {
    size_t cur = strlen(streamed);
    (void)user;
    if (cur + len + 3 < sizeof streamed) {
        streamed[cur] = stream ? 'E' : 'O';
        memcpy(streamed + cur + 1, data, len);
        streamed[cur + 1 + len] = 0;
    }
}

/* HTTP transport stub: answers like a web server and like the Claude API */
static char last_req[2048];
static int fake_http(void *user, const waka_http_request *rq, waka_http_response *rs) {
    int i;
    (void)user;
    snprintf(last_req, sizeof last_req, "%s %s", rq->method, rq->url);
    for (i = 0; i < rq->n_headers; i++) {
        strncat(last_req, " | ", sizeof last_req - strlen(last_req) - 1);
        strncat(last_req, rq->headers[i], sizeof last_req - strlen(last_req) - 1);
    }
    if (strstr(rq->url, "unreachable")) { rs->error = strdup("no route to host"); return 1; }
    rs->status = 200;
    if (strstr(rq->url, "/v1/messages")) {
        const char *b = "{\"id\":\"msg_1\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"claude-opus-5-5\","
                        "\"content\":[{\"type\":\"text\",\"text\":\"Hello from the stub\"}],"
                        "\"stop_reason\":\"end_turn\",\"usage\":{\"input_tokens\":3,\"output_tokens\":4}}";
        rs->headers = strdup("content-type: application/json\n");
        rs->body = strdup(b);
        rs->body_len = strlen(b);
    } else {
        rs->headers = strdup("content-type: text/plain\nx-test: yes\n");
        rs->body = strdup("stub body");
        rs->body_len = 9;
    }
    return 0;
}

/* interrupt from another thread */
static void sleep_ms(int ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
#endif
}
static char *interrupted_result;
#ifdef _WIN32
static DWORD WINAPI loop_thread(LPVOID vm) { interrupted_result = waka_eval((waka_vm *)vm, "var i = 0; while true { i += 1; }", 30); return 0; }
#else
static void *loop_thread(void *vm) { interrupted_result = waka_eval((waka_vm *)vm, "var i = 0; while true { i += 1; }", 30); return NULL; }
#endif

int main(void) {
    waka_config cfg;
    waka_vm *vm, *vm2, *net;
    char *r;
    const char *tmp = getenv("TMPDIR");
    char code[512];

    printf("libwaka %s (API %d)\n", waka_version(), WAKA_API_VERSION);
    waka_config_init(&cfg);
    vm = waka_new(&cfg);
    g_vm = vm;
    if (!vm) { printf("FAIL waka_new returned NULL\n"); return 1; }

    check_eval("value", vm, "let x = 6 * 7; x", "\"value\":\"42\"");
    check_eval("value_json", vm, "x", "\"value_json\":42");
    check_eval("persist", vm, "x + 1", "\"value\":\"43\"");
    check_eval("json map", vm, "{\"a\": [1, 2.5, \"s\", true, none]}", "\"value_json\":{\"a\":[1,2.5,\"s\",true,null]}");
    check_eval("stdout", vm, "println(\"hi\"); eprintln(\"warn\")", "\"stdout\":\"hi\\n\",\"stderr\":\"warn\\n\"");
    check_eval("functions persist", vm, "fn sq(n: int) -> int { return n * n; }", "\"ok\":true");
    check_eval("call persisted fn", vm, "sq(9)", "\"value\":\"81\"");
    check_eval("runtime error", vm, "[1, 2][5]", "\"kind\":\"index\"");
    check_eval("syntax error", vm, "let = ;", "\"kind\":\"syntax\"");
    check_eval("goroutines", vm, "let ch = chan(); go fn() { ch.send(5); }(); ch.recv() * 2", "\"value\":\"10\"");

    waka_set_output_handler(vm, on_output, NULL);
    r = ev(vm, "print(\"a\"); eprint(\"b\"); print(\"c\")");
    waka_string_free(r);
    expect("output handler", streamed, "OaEbOc");
    waka_set_output_handler(vm, NULL, NULL);

    waka_register_function(vm, "host_add", host_add, NULL);
    waka_register_function(vm, "host_fail", host_fail, NULL);
    waka_register_function(vm, "host_reenter", host_reenter, NULL);
    check_eval("host fn", vm, "host_add(2, 3).sum", "\"value\":\"5\"");
    check_eval("host fn kwargs", vm, "host_add(2, 3, unit: \"m\").args", "\"value_json\":[2,3,{\"unit\":\"m\"}]");
    check_eval("host fn error", vm, "host_fail()", "battery too low");
    check_eval("reentrancy refused", vm, "host_reenter().error.kind", "\"value_json\":\"usage\"");
    check_eval("bad host name", vm, "1", "\"ok\":true");
    if (waka_register_function(vm, "bad name", host_add, NULL) == 0) { fail++; printf("FAIL bad host name accepted\n"); } else pass++;

    check_eval("sandbox shell", vm, "$`echo hi`", "\"kind\":\"permission\"");
    check_eval("sandbox net", vm, "http.get(\"http://example.com\")", "\"kind\":\"permission\"");
    check_eval("sandbox env", vm, "os.env(\"HOME\")", "\"kind\":\"permission\"");
    check_eval("sandbox read", vm, "fs.read(\"/etc/hosts\")", "\"kind\":\"permission\"");
    check_eval("app wording (files)", vm, "fs.read(\"/etc/hosts\")", "outside the folders the app allows");
    check_eval("app wording (caps)", vm, "$`echo hi`", "the app has not enabled it (allow_shell)");
    snprintf(code, sizeof code, "let p = os.tempDir() + \"/libwaka_test.txt\"; fs.write(p, \"ok\"); fs.read(p)");
    check_eval("temp dir writable", vm, code, "\"value_json\":\"ok\"");
    (void)tmp;

    r = waka_eval(vm, "var n = 0; while true { n += 1; }", 0.3);
    expect("timeout", r, "\"kind\":\"limit\"");
    waka_string_free(r);
    {
#ifdef _WIN32
        HANDLE th = CreateThread(NULL, 0, loop_thread, vm, 0, NULL);
        sleep_ms(300);
        waka_interrupt(vm);
        WaitForSingleObject(th, INFINITE);
#else
        pthread_t th;
        pthread_create(&th, NULL, loop_thread, vm);
        sleep_ms(300);
        waka_interrupt(vm);
        pthread_join(th, NULL);
#endif
        expect("interrupt", interrupted_result, "\"kind\":\"interrupted\"");
        waka_string_free(interrupted_result);
    }
    check_eval("usable after interrupt", vm, "x", "\"value\":\"42\"");

    vm2 = waka_new(&cfg);
    check_eval("separate sessions", vm2, "x", "\"kind\":\"name\"");
    check_eval("vm2 state", vm2, "let x = 1; x", "\"value\":\"1\"");
    check_eval("vm1 unaffected", vm, "x", "\"value\":\"42\"");
    waka_free(vm2);

    waka_reset(vm);
    check_eval("reset clears state", vm, "x", "\"kind\":\"name\"");
    check_eval("reset keeps host fns", vm, "host_add(1, 1).sum", "\"value\":\"2\"");

    /* HTTP through the host transport, including the ai module */
    waka_set_http_handler(fake_http, NULL);
    waka_config_init(&cfg);
    cfg.allow_net = 1;
    net = waka_new(&cfg);
    check_eval("http via host", net, "let r = http.get(\"https://example.test/path\", headers: {\"X-A\": \"1\"}); [r.status, r.body, r.headers[\"x-test\"]]",
               "\"value_json\":[200,\"stub body\",\"yes\"]");
    expect("http request seen", last_req, "GET https://example.test/path | X-A: 1");
    check_eval("http failure", net, "http.get(\"https://unreachable.test/\")", "no route to host");
    check_eval("ai via host", net, "ai.configure(api_key: \"test-key\"); ai.complete(\"Say hello\").text", "\"value_json\":\"Hello from the stub\"");
    expect("ai request seen", last_req, "POST https://api.anthropic.com/v1/messages");
    expect("ai key header", last_req, "x-api-key: test-key");
    waka_set_http_handler(NULL, NULL);
    waka_free(net);

    r = waka_check("let a = 1;\na = 2;\nprintln(undefined_thing);");
    expect("check immutable", r, "immutable-assign");
    expect("check undefined", r, "undefined-name");
    waka_string_free(r);
    r = waka_format("fn f(a,b){return a+b;}");
    expect("format", r, "\"code\":\"fn f(a, b) {\\n    return a + b;\\n}\\n\"");
    waka_string_free(r);

    /* allocation churn across many calls (run with WAKA_GC_STRESS=N for torture) */
    {
        int i;
        for (i = 0; i < 200 && !fail; i++) {
            r = ev(vm, "var l = []; for i in 0..200 { l.push({\"k\": f\"v{i}\"}); } l.len()");
            if (!strstr(r, "\"value\":\"200\"")) { fail++; printf("FAIL churn %d: %s\n", i, r); }
            waka_string_free(r);
        }
        if (!fail) pass++;
    }

    {
        waka_vm *t;
        waka_config_init(&cfg);
        cfg.temp_dir = "/libwaka-test-cache";   /* process-wide override, as an Android app would pass getCacheDir() */
        t = waka_new(&cfg);
        check_eval("temp_dir override", t, "os.tempDir()", "\"value_json\":\"/libwaka-test-cache\"");
        waka_free(t);
    }

    waka_free(vm);
    printf("embed passed: %d, failed: %d\n", pass, fail);
    return fail ? 1 : 0;
}
