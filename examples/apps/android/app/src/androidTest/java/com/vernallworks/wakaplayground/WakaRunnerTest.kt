package com.vernallworks.wakaplayground

import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.platform.app.InstrumentationRegistry
import org.json.JSONObject
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import java.io.File
import kotlin.concurrent.thread

/** Runs the bundled example scripts through the same runner the app uses. */
@RunWith(AndroidJUnit4::class)
class WakaRunnerTest {
    private val context = InstrumentationRegistry.getInstrumentation().targetContext
    private lateinit var runner: WakaRunner
    private lateinit var samples: List<Sample>

    @Before fun setUp() {
        runner = WakaRunner(context, allowNetwork = false)
        samples = Sample.loadAll(context)
    }

    @After fun tearDown() = runner.close()

    private fun run(id: String, r: WakaRunner = runner): Pair<RunResult, String> {
        val s = samples.first { it.id.endsWith(id) }
        val out = StringBuffer()
        return r.run(s.code) { _, t -> out.append(t) } to out.toString()
    }

    @Test fun samplesAreBundled() {
        assertEquals(8, samples.size)
        assertEquals("Hello", samples.first().title)
    }

    @Test fun hello() {
        val (r, out) = run("hello")
        assertTrue(r.json, r.ok)
        assertEquals(55, r.valueJson)
        assertTrue(out.contains("Hello from Waka Playground!"))
        assertTrue(out.contains("Running on android"))
    }

    @Test fun data() {
        val (r, out) = run("data")
        assertTrue(r.json, r.ok)
        assertTrue(out.contains("Over 15: [Book, Taxi]"))
    }

    @Test fun deviceHostFunction() {
        val (r, _) = run("device")
        assertTrue(r.json, r.ok)
        assertEquals("Android", (r.valueJson as JSONObject).getString("platform"))
    }

    @Test fun filesInAppStorage() {
        val (r, _) = run("files")
        assertTrue(r.json, r.ok)
        assertTrue(File(context.filesDir, "notes.txt").exists())
    }

    @Test fun sandboxRefusesSystemFiles() {
        assertEquals("permission", run("sandbox").first.errorKind)
    }

    @Test fun networkNeedsPermission() {
        assertEquals("permission", run("web").first.errorKind)
    }

    @Test fun headlinesNeedsKey() {
        WakaRunner(context, allowNetwork = true).use { net ->
            val (r, _) = run("headlines", net)
            assertTrue(r.json, r.errorMessage?.contains("API key") == true)
        }
    }

    @Test fun stop() {
        var result: RunResult? = null
        val t = thread { result = run("stop").first }
        Thread.sleep(500)
        runner.stop()
        t.join(10_000)
        assertEquals("interrupted", result?.errorKind)
    }
}
