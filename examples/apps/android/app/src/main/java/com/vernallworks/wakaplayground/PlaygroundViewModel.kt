package com.vernallworks.wakaplayground

import android.app.Application
import android.os.Handler
import android.os.Looper
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.lifecycle.AndroidViewModel
import kotlin.concurrent.thread

enum class Kind { STDOUT, STDERR, RESULT, ERROR }
data class Chunk(val text: String, val kind: Kind)

class PlaygroundViewModel(app: Application) : AndroidViewModel(app) {
    val samples: List<Sample> = Sample.loadAll(app)
    var selected by mutableStateOf(samples.firstOrNull())
        private set
    var code by mutableStateOf(selected?.code ?: "")
    val output = mutableStateListOf<Chunk>()
    var running by mutableStateOf(false)
        private set
    var lastDurationMs by mutableStateOf<Double?>(null)
        private set
    var allowNetwork by mutableStateOf(false)
        private set
    var apiKey by mutableStateOf("")
        private set

    private val main = Handler(Looper.getMainLooper())
    private var runner = WakaRunner(app, allowNetwork = false)
    private val maxOutput = 60_000
    private var outputSize = 0

    fun select(sample: Sample) {
        selected = sample
        code = sample.code
        output.clear()
        outputSize = 0
        lastDurationMs = null
    }

    fun select(id: String) {
        samples.firstOrNull { it.id == id || it.id.endsWith("-$id") }?.let { select(it) }
    }

    fun updateAllowNetwork(on: Boolean) {
        if (on == allowNetwork || running) return
        allowNetwork = on
        runner.close()
        runner = WakaRunner(getApplication(), on).also { it.setApiKey(apiKey) }
    }

    fun updateApiKey(key: String) {
        apiKey = key
        runner.setApiKey(key)
    }

    fun run() {
        if (running) return
        running = true
        output.clear()
        outputSize = 0
        lastDurationMs = null
        val r = runner
        val src = code
        thread(name = "waka-run") {
            val result = r.run(src) { stream, text -> main.post { append(text, if (stream == 0) Kind.STDOUT else Kind.STDERR) } }
            main.post { finish(result) }
        }
    }

    fun stop() = runner.stop()

    private fun append(text: String, kind: Kind) {
        if (outputSize > maxOutput) return
        outputSize += text.length
        val last = output.lastOrNull()
        if (last != null && last.kind == kind) output[output.size - 1] = Chunk(last.text + text, kind)
        else output.add(Chunk(text, kind))
    }

    private fun finish(r: RunResult) {
        running = false
        lastDurationMs = r.durationMs
        when {
            r.errorKind != null -> {
                val at = if (r.errorLine > 0) " (line ${r.errorLine})" else ""
                output.add(Chunk("${r.errorKind} error$at: ${r.errorMessage}", Kind.ERROR))
            }
            r.value != null && r.value != "none" -> output.add(Chunk("→ ${r.value}", Kind.RESULT))
        }
    }

    override fun onCleared() = runner.close()
}
