package com.vernallworks.wakaplayground

import android.content.Context
import android.os.Build
import com.vernallworks.waka.Waka
import org.json.JSONObject
import java.util.concurrent.atomic.AtomicReference

/** A bundled example script (assets/NN-name.wk, shared with the iOS app). */
data class Sample(val id: String, val title: String, val code: String) {
    companion object {
        private val titles = mapOf(
            "hello" to "Hello", "data" to "Data & structs", "device" to "Device info (host function)",
            "files" to "Files in the app sandbox", "sandbox" to "Sandbox says no", "web" to "Web request",
            "headlines" to "AI headlines agent", "stop" to "Stop a runaway script",
        )

        fun loadAll(context: Context): List<Sample> =
            (context.assets.list("") ?: emptyArray()).filter { it.endsWith(".wk") }.sorted().map { file ->
                val id = file.removeSuffix(".wk")
                val key = id.substringAfter('-')
                Sample(id, titles[key] ?: key.replaceFirstChar { it.uppercase() },
                       context.assets.open(file).bufferedReader().use { it.readText() })
            }
    }
}

/** The result of a run, parsed from libwaka's JSON. */
data class RunResult(val ok: Boolean, val value: String?, val valueJson: Any?, val errorKind: String?,
                     val errorMessage: String?, val errorLine: Int, val durationMs: Double, val json: String) {
    companion object {
        fun parse(json: String): RunResult {
            val o = JSONObject(json)
            val e = o.optJSONObject("error")
            return RunResult(
                ok = o.optBoolean("ok"),
                value = if (o.isNull("value")) null else o.optString("value"),
                valueJson = if (o.isNull("value_json")) null else o.opt("value_json"),
                errorKind = e?.optString("kind"),
                errorMessage = e?.optString("message"),
                errorLine = e?.optInt("line") ?: 0,
                durationMs = o.optDouble("duration_ms", 0.0),
                json = json,
            )
        }
    }
}

/** Owns the WakaWaka session and the host functions scripts can call. Not tied to the UI. */
class WakaRunner(context: Context, val allowNetwork: Boolean) : AutoCloseable {
    private val apiKey = AtomicReference<String?>(null)
    val documentsDir: String = context.filesDir.path
    private val waka: Waka

    init {
        Waka.useDefaultHttpTransport()
        waka = Waka(
            Waka.Config()
                .allowNet(allowNetwork)
                .writeDir(documentsDir)
                .tempDir(context.cacheDir.path)   // Android apps have no TMPDIR
                .timeout(120.0)
        )
        val appVersion = context.packageManager.getPackageInfo(context.packageName, 0).versionName ?: "?"
        waka.register("device") { _ ->
            JSONObject()
                .put("platform", "Android")
                .put("model", "${Build.MANUFACTURER} ${Build.MODEL}")
                .put("os_version", "Android ${Build.VERSION.RELEASE} (API ${Build.VERSION.SDK_INT})")
                .put("app_version", appVersion)
                .toString()
        }
        waka.register("documentsDir") { _ -> JSONObject.quote(documentsDir) }
        waka.register("secret") { args ->
            val key = apiKey.get()
            if (args.contains("\"anthropic\"") && key != null) JSONObject.quote(key) else null
        }
    }

    /** The key is kept in memory only. */
    fun setApiKey(key: String?) = apiKey.set(key?.takeIf { it.isNotBlank() })

    /** Runs code in a fresh session state. Blocks: call it off the main thread. */
    fun run(code: String, onOutput: (Int, String) -> Unit): RunResult {
        waka.reset()
        waka.setOutputListener { stream, text -> onOutput(stream, text) }
        try {
            return RunResult.parse(waka.eval(code))
        } finally {
            waka.setOutputListener(null)
        }
    }

    fun stop() = waka.interrupt()

    override fun close() = waka.close()
}
