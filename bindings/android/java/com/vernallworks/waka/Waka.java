/*
 * WakaWaka for Android (and any JVM): a thin wrapper over libwaka.
 *
 * Copyright (c) 2025-2026 Vern AllWorks LLC (vernallworks.com). MIT License.
 *
 *   Waka.useDefaultHttpTransport();            // http and ai modules use HttpURLConnection
 *   try (Waka waka = new Waka(new Waka.Config().allowNet(true))) {
 *       String json = waka.eval("let x = 6 * 7; x");   // {"ok":true,"value":"42","value_json":42,...}
 *   }
 *
 * Every call blocks until the interpreter is done, so call it off the main
 * (UI) thread. Results are JSON strings; parse them with org.json.JSONObject.
 */
package com.vernallworks.waka;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;

public final class Waka implements AutoCloseable {
    private static boolean loaded;

    static {
        try {
            System.loadLibrary("waka");
            loaded = true;
        } catch (UnsatisfiedLinkError e) {
            loaded = false;   // call Waka.load(path) explicitly
        }
    }

    /** Load libwaka from an explicit path (only needed outside an app's jniLibs). */
    public static synchronized void load(String path) {
        if (!loaded) {
            System.load(path);
            loaded = true;
        }
    }

    /** Sandbox and limits for a session. The sandbox is on by default. */
    public static final class Config {
        boolean sandbox = true, allowNet, allowShell, allowFfi, allowEnv;
        List<String> readDirs = new ArrayList<>(), writeDirs = new ArrayList<>();
        String tempDir;
        double timeout;
        long maxMemory, maxOutput, maxSteps;

        public Config sandbox(boolean on) { sandbox = on; return this; }
        public Config allowNet(boolean on) { allowNet = on; return this; }
        public Config allowShell(boolean on) { allowShell = on; return this; }
        public Config allowFfi(boolean on) { allowFfi = on; return this; }
        public Config allowEnv(boolean on) { allowEnv = on; return this; }
        /** A directory scripts may read, e.g. context.getFilesDir().getPath(). */
        public Config readDir(String dir) { readDirs.add(dir); return this; }
        /** A directory scripts may read and write. */
        public Config writeDir(String dir) { writeDirs.add(dir); return this; }
        /** Scratch directory for os.tempDir(), e.g. context.getCacheDir().getPath(). Apps have no TMPDIR, so set this. */
        public Config tempDir(String dir) { tempDir = dir; return this; }
        /** Default seconds per eval (0 = none). */
        public Config timeout(double seconds) { timeout = seconds; return this; }
        public Config maxMemory(long bytes) { maxMemory = bytes; return this; }
        public Config maxOutput(long bytes) { maxOutput = bytes; return this; }
        public Config maxSteps(long steps) { maxSteps = steps; return this; }
    }

    /** A function WakaWaka code can call. Receives the arguments as a JSON array, returns JSON (or null). */
    public interface HostFunction {
        String call(String argsJson) throws Exception;
    }

    /** Live stdout (stream 0) and stderr (stream 1) while code runs. */
    public interface OutputListener {
        void onOutput(int stream, String text);
    }

    /** HTTP transport for the http and ai modules (Android has no libcurl). */
    public interface HttpTransport {
        Response request(String method, String url, String[] headers, byte[] body, double timeoutSeconds) throws IOException;

        final class Response {
            public final int status;
            public final String headers;   // "Name: value\n" lines
            public final byte[] body;

            public Response(int status, String headers, byte[] body) {
                this.status = status;
                this.headers = headers;
                this.body = body;
            }
        }
    }

    private long handle;

    public Waka() { this(new Config()); }

    public Waka(Config c) {
        if (!loaded) throw new IllegalStateException("libwaka is not loaded: call Waka.load(path)");
        handle = nativeNew(c.sandbox, c.allowNet, c.allowShell, c.allowFfi, c.allowEnv,
                c.readDirs.toArray(new String[0]), c.writeDirs.toArray(new String[0]), c.tempDir,
                c.timeout, c.maxMemory, c.maxOutput, c.maxSteps);
        if (handle == 0) throw new IllegalStateException("libwaka could not create an interpreter");
    }

    /** Run code in this session; state persists between calls. Returns the result as JSON. */
    public String eval(String code) { return eval(code, 0); }

    public String eval(String code, double timeoutSeconds) {
        return utf8(nativeEval(live(), bytes(code), timeoutSeconds));
    }

    /** Expose fn to WakaWaka code as a global function called name. */
    public void register(String name, HostFunction fn) {
        if (nativeRegister(live(), name, fn) != 0) throw new IllegalArgumentException("invalid function name: " + name);
    }

    public void setOutputListener(OutputListener listener) { nativeSetOutput(live(), listener); }

    /** Stop the code currently running in this session (from any thread). */
    public void interrupt() { if (handle != 0) nativeInterrupt(handle); }

    /** Discard all variables and functions; registered host functions are kept. */
    public void reset() { nativeReset(live()); }

    @Override
    public synchronized void close() {
        if (handle != 0) {
            nativeFree(handle);
            handle = 0;
        }
    }

    /** Static diagnostics as JSON, without running the code. */
    public static String check(String code) { return utf8(nativeCheck(bytes(code))); }

    /** Formatted code as JSON: {"ok":true,"code":"..."}. */
    public static String format(String code) { return utf8(nativeFormat(bytes(code))); }

    public static String version() { return nativeVersion(); }

    /** Use transport for every http:// and https:// request, process-wide (null removes it). */
    public static void setHttpTransport(HttpTransport transport) { nativeSetHttp(transport); }

    /** Use HttpURLConnection for HTTP. Requires the INTERNET permission in the app manifest. */
    public static void useDefaultHttpTransport() { setHttpTransport(new UrlConnectionTransport()); }

    private long live() {
        if (handle == 0) throw new IllegalStateException("this Waka session is closed");
        return handle;
    }

    private static byte[] bytes(String s) { return s.getBytes(StandardCharsets.UTF_8); }

    private static String utf8(byte[] b) { return b == null ? null : new String(b, StandardCharsets.UTF_8); }

    // ── called from native code ──

    /** Returns UTF-8 bytes; the first byte is 0 for a result and 1 for an error message. */
    private static byte[] callHost(HostFunction fn, byte[] args) {
        String out;
        byte tag = 0;
        try {
            out = fn.call(utf8(args));
        } catch (Throwable t) {
            tag = 1;
            out = t.getMessage() != null ? t.getMessage() : t.toString();
        }
        if (out == null) return new byte[] { 2 };   // none
        byte[] b = bytes(out), r = new byte[b.length + 1];
        r[0] = tag;
        System.arraycopy(b, 0, r, 1, b.length);
        return r;
    }

    private static void callOutput(OutputListener l, int stream, byte[] data) {
        try {
            l.onOutput(stream, utf8(data));
        } catch (Throwable ignored) {
            // a listener must not break the running code
        }
    }

    /** Returns {Integer status, byte[] headers, byte[] body} or {null, byte[] error, null}. Strings travel as UTF-8. */
    private static Object[] callHttp(HttpTransport t, byte[] method, byte[] url, byte[] headers, byte[] body, double timeout) {
        try {
            String hs = utf8(headers);
            String[] hv = hs.isEmpty() ? new String[0] : hs.split("\n");
            HttpTransport.Response r = t.request(utf8(method), utf8(url), hv, body, timeout);
            return new Object[] { r.status, bytes(r.headers != null ? r.headers : ""), r.body != null ? r.body : new byte[0] };
        } catch (Throwable e) {
            return new Object[] { null, bytes(e.getMessage() != null ? e.getMessage() : e.toString()), null };
        }
    }

    /** HTTP over java.net.HttpURLConnection. */
    public static final class UrlConnectionTransport implements HttpTransport {
        @Override
        public Response request(String method, String url, String[] headers, byte[] body, double timeoutSeconds) throws IOException {
            HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
            int ms = timeoutSeconds > 0 ? (int) Math.min(Integer.MAX_VALUE, timeoutSeconds * 1000) : 120000;
            c.setConnectTimeout(ms);
            c.setReadTimeout(ms);
            c.setInstanceFollowRedirects(true);
            c.setRequestMethod(method);
            for (String h : headers) {
                int i = h.indexOf(':');
                if (i > 0) c.setRequestProperty(h.substring(0, i).trim(), h.substring(i + 1).trim());
            }
            if (body != null && body.length > 0) {
                c.setDoOutput(true);
                c.setFixedLengthStreamingMode(body.length);
                try (OutputStream os = c.getOutputStream()) {
                    os.write(body);
                }
            }
            int status = c.getResponseCode();
            StringBuilder hs = new StringBuilder();
            for (Map.Entry<String, List<String>> e : c.getHeaderFields().entrySet()) {
                if (e.getKey() == null) continue;   // status line
                for (String v : e.getValue()) hs.append(e.getKey()).append(": ").append(v).append('\n');
            }
            InputStream in = status >= 400 ? c.getErrorStream() : c.getInputStream();
            ByteArrayOutputStream buf = new ByteArrayOutputStream();
            if (in != null) {
                try (InputStream s = in) {
                    byte[] chunk = new byte[16384];
                    int n;
                    while ((n = s.read(chunk)) > 0) buf.write(chunk, 0, n);
                }
            }
            c.disconnect();
            return new Response(status, hs.toString(), buf.toByteArray());
        }
    }

    // ── native methods (bindings/android/waka_jni.c) ──
    private static native long nativeNew(boolean sandbox, boolean net, boolean shell, boolean ffi, boolean env,
                                         String[] readDirs, String[] writeDirs, String tempDir, double timeout,
                                         long maxMemory, long maxOutput, long maxSteps);
    private static native byte[] nativeEval(long vm, byte[] code, double timeout);
    private static native int nativeRegister(long vm, String name, HostFunction fn);
    private static native void nativeSetOutput(long vm, OutputListener listener);
    private static native void nativeInterrupt(long vm);
    private static native void nativeReset(long vm);
    private static native void nativeFree(long vm);
    private static native byte[] nativeCheck(byte[] code);
    private static native byte[] nativeFormat(byte[] code);
    private static native String nativeVersion();
    private static native void nativeSetHttp(HttpTransport transport);
}
