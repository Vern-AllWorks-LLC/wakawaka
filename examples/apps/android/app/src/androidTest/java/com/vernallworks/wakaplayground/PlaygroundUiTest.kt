package com.vernallworks.wakaplayground

import androidx.compose.ui.test.hasText
import androidx.compose.ui.test.junit4.createAndroidComposeRule
import androidx.compose.ui.test.onNodeWithTag
import androidx.compose.ui.test.onNodeWithText
import androidx.compose.ui.test.performClick
import androidx.test.ext.junit.runners.AndroidJUnit4
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith

@RunWith(AndroidJUnit4::class)
class PlaygroundUiTest {
    @get:Rule val rule = createAndroidComposeRule<MainActivity>()

    private fun waitForText(text: String, timeoutMs: Long = 15_000) =
        rule.waitUntil(timeoutMs) { rule.onAllNodes(hasText(text, substring = true)).fetchSemanticsNodes().isNotEmpty() }

    @Test fun runHello() {
        rule.onNodeWithTag("run").performClick()
        waitForText("Hello from Waka Playground!")
        waitForText("→ 55")
    }

    @Test fun pickExampleAndStop() {
        rule.onNodeWithTag("examples").performClick()
        rule.onNodeWithText("Stop a runaway script").performClick()
        rule.onNodeWithTag("run").performClick()
        rule.waitUntil(10_000) { rule.onAllNodes(hasText("Stop")).fetchSemanticsNodes().isNotEmpty() }
        Thread.sleep(800)
        rule.onNodeWithTag("stop").performClick()
        waitForText("interrupted")
    }
}
