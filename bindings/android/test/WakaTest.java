/* Tests for the Java wrapper. Runs on a desktop JVM and on Android (dalvikvm). */
import com.vernallworks.waka.Waka;

import java.io.IOException;
import java.nio.charset.StandardCharsets;

public class WakaTest {
    static int pass, fail;

    static void expect(String name, String got, String needle) {
        if (got != null && got.contains(needle)) pass++;
        else {
            fail++;
            System.out.println("FAIL " + name + ": expected " + needle + "\n  got: " + got);
        }
    }

    public static void main(String[] args) throws Exception {
        if (args.length > 0) Waka.load(args[0]);
        System.out.println("libwaka " + Waka.version());

        try (Waka w = new Waka()) {
            expect("value", w.eval("let x = 6 * 7; x"), "\"value_json\":42");
            expect("persist", w.eval("x + 1"), "\"value_json\":43");
            expect("stdout", w.eval("println(\"hi\")"), "\"stdout\":\"hi\\n\"");
            expect("unicode", w.eval("let s = \"héllo 🌍 世界\"; s.len()"), "\"value_json\":10");
            expect("unicode out", w.eval("\"🌍\" + \"✓\""), "🌍✓");
            expect("error", w.eval("[1][3]"), "\"kind\":\"index\"");

            w.register("add", argsJson -> {
                String[] p = argsJson.replaceAll("[\\[\\]\\s]", "").split(",");
                return String.valueOf(Integer.parseInt(p[0]) + Integer.parseInt(p[1]));
            });
            w.register("boom", a -> { throw new IllegalStateException("sensor offline"); });
            w.register("nothing", a -> null);
            w.register("echo", a -> a);
            expect("host fn", w.eval("add(20, 22)"), "\"value_json\":42");
            expect("host exception", w.eval("boom()"), "sensor offline");
            expect("host none", w.eval("nothing() == none"), "\"value_json\":true");
            expect("host unicode", w.eval("echo(\"🚀\", k: \"ü\")"), "[\"🚀\",{\"k\":\"ü\"}]");

            final StringBuilder seen = new StringBuilder();
            w.setOutputListener((stream, text) -> seen.append(stream).append(text));
            w.eval("print(\"a\"); eprint(\"b\")");
            w.setOutputListener(null);
            expect("listener", seen.toString(), "0a1b");

            expect("sandbox", w.eval("$`echo hi`"), "\"kind\":\"permission\"");
            expect("timeout", w.eval("while true { }", 0.3), "\"kind\":\"limit\"");

            final String[] r = new String[1];
            Thread t = new Thread(() -> r[0] = w.eval("var i = 0; while true { i += 1; }", 30));
            t.start();
            Thread.sleep(300);
            w.interrupt();
            t.join();
            expect("interrupt", r[0], "\"kind\":\"interrupted\"");

            w.reset();
            expect("reset", w.eval("x"), "\"kind\":\"name\"");
            expect("reset keeps host fns", w.eval("add(1, 2)"), "\"value_json\":3");
        }

        Waka.setHttpTransport((method, url, headers, body, timeout) -> {
            if (url.contains("/v1/messages")) {
                String b = "{\"id\":\"m\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"claude-opus-5-5\","
                         + "\"content\":[{\"type\":\"text\",\"text\":\"Hi from Java 👋\"}],\"stop_reason\":\"end_turn\","
                         + "\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}";
                return new Waka.HttpTransport.Response(200, "content-type: application/json\n", b.getBytes(StandardCharsets.UTF_8));
            }
            if (url.contains("fail")) throw new IOException("airplane mode");
            String hs = String.join(";", headers);
            return new Waka.HttpTransport.Response(201, "x-echo: " + method + "\n", (url + "|" + hs).getBytes(StandardCharsets.UTF_8));
        });
        try (Waka net = new Waka(new Waka.Config().allowNet(true))) {
            expect("http", net.eval("let r = http.get(\"https://example.test/a\", headers: {\"X-K\": \"v\"}); [r.status, r.body, r.headers[\"x-echo\"]]"),
                   "[201,\"https://example.test/a|X-K: v\",\"GET\"]");
            expect("http failure", net.eval("http.get(\"https://fail.test/\")"), "airplane mode");
            expect("ai", net.eval("ai.configure(api_key: \"k\"); ai.complete(\"hi\").text"), "Hi from Java 👋");
        }

        if (System.getenv("WAKA_TEST_NETWORK") != null) {
            Waka.useDefaultHttpTransport();
            try (Waka net = new Waka(new Waka.Config().allowNet(true))) {
                expect("real https", net.eval("http.get(\"https://example.com/\").status", 30), "\"value_json\":200");
            }
        }
        Waka.setHttpTransport(null);

        try (Waka t = new Waka(new Waka.Config().tempDir("/app-cache-dir"))) {
            expect("tempDir", t.eval("os.tempDir()"), "\"value_json\":\"/app-cache-dir\"");
        }

        expect("check", Waka.check("let a = 1; a = 2;"), "immutable-assign");
        expect("format", Waka.format("fn f(a,b){return a+b;}"), "fn f(a, b) {");

        System.out.println("java passed: " + pass + ", failed: " + fail);
        System.exit(fail == 0 ? 0 : 1);
    }
}
