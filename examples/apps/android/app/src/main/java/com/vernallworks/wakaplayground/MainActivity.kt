package com.vernallworks.wakaplayground

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.viewModels
import androidx.compose.foundation.background
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.List
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.Settings
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.SpanStyle
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.buildAnnotatedString
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.input.KeyboardCapitalization
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.withStyle
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.vernallworks.waka.Waka

class MainActivity : ComponentActivity() {
    private val vm: PlaygroundViewModel by viewModels()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        // `adb shell am start -n com.vernallworks.wakaplayground/.MainActivity -e autorun hello` (screenshots, demos)
        val autorun = if (savedInstanceState == null) intent.getStringExtra("autorun") else null
        if (intent.getBooleanExtra("allowNetwork", false)) vm.updateAllowNetwork(true)
        setContent {
            MaterialTheme(colorScheme = lightColorScheme()) {
                PlaygroundScreen(vm)
            }
            if (autorun != null) LaunchedEffect(Unit) { vm.select(autorun); vm.run() }
        }
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun PlaygroundScreen(vm: PlaygroundViewModel) {
    var menu by remember { mutableStateOf(false) }
    var settings by remember { mutableStateOf(false) }
    Scaffold(
        topBar = {
            TopAppBar(
                title = { Text(vm.selected?.title ?: "Waka Playground", maxLines = 1) },
                navigationIcon = {
                    IconButton(onClick = { menu = true }, modifier = Modifier.testTag("examples")) {
                        Icon(Icons.Filled.List, contentDescription = "Examples")
                    }
                    DropdownMenu(expanded = menu, onDismissRequest = { menu = false }) {
                        vm.samples.forEach { s ->
                            DropdownMenuItem(text = { Text(s.title) }, onClick = { vm.select(s); menu = false })
                        }
                    }
                },
                actions = {
                    IconButton(onClick = { settings = true }, modifier = Modifier.testTag("settings")) {
                        Icon(Icons.Filled.Settings, contentDescription = "Settings")
                    }
                },
            )
        },
    ) { pad ->
        Column(Modifier.padding(pad).fillMaxSize()) {
            BasicTextField(
                value = vm.code,
                onValueChange = { vm.code = it },
                textStyle = TextStyle(fontFamily = FontFamily.Monospace, fontSize = 13.sp, color = Color(0xFF1B1F24)),
                keyboardOptions = KeyboardOptions(capitalization = KeyboardCapitalization.None, autoCorrectEnabled = false, keyboardType = KeyboardType.Ascii),
                // scroll sideways instead of wrapping long lines
                modifier = Modifier.weight(1f).fillMaxWidth().verticalScroll(rememberScrollState())
                    .horizontalScroll(rememberScrollState()).padding(12.dp).testTag("editor"),
            )
            HorizontalDivider()
            Row(Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 6.dp), verticalAlignment = Alignment.CenterVertically) {
                if (vm.running) {
                    Button(onClick = vm::stop, colors = ButtonDefaults.buttonColors(containerColor = Color(0xFFC62828)),
                           modifier = Modifier.testTag("stop")) { Text("Stop") }
                    Spacer(Modifier.width(12.dp))
                    CircularProgressIndicator(Modifier.size(22.dp), strokeWidth = 2.dp)
                } else {
                    Button(onClick = vm::run, modifier = Modifier.testTag("run")) {
                        Icon(Icons.Filled.PlayArrow, contentDescription = null)
                        Spacer(Modifier.width(4.dp))
                        Text("Run")
                    }
                }
                Spacer(Modifier.weight(1f))
                vm.lastDurationMs?.let { Text("%.1f ms".format(it), style = MaterialTheme.typography.labelSmall, color = Color.Gray) }
                if (vm.allowNetwork) Text("  🌐", fontSize = 14.sp)
            }
            Console(vm.output, Modifier.weight(1f))
        }
    }
    if (settings) SettingsDialog(vm) { settings = false }
}

@Composable
fun Console(output: List<Chunk>, modifier: Modifier = Modifier) {
    val scroll = rememberScrollState()
    LaunchedEffect(output.size, output.lastOrNull()?.text?.length) { scroll.animateScrollTo(scroll.maxValue) }
    val text: AnnotatedString = buildAnnotatedString {
        if (output.isEmpty()) withStyle(SpanStyle(color = Color.Gray)) { append("Output appears here.") }
        output.forEach { c ->
            val color = when (c.kind) {
                Kind.STDOUT -> Color(0xFFEAEAEA)
                Kind.STDERR -> Color(0xFFFFB74D)
                Kind.RESULT -> Color(0xFF81C784)
                Kind.ERROR -> Color(0xFFFF8A80)
            }
            withStyle(SpanStyle(color = color)) { append(c.text) }
            if (c.kind == Kind.RESULT || c.kind == Kind.ERROR || !c.text.endsWith("\n")) append("\n")
        }
    }
    SelectionContainer(modifier.fillMaxWidth().background(Color(0xFF1C1F24)).verticalScroll(scroll).padding(10.dp)) {
        Text(text, fontFamily = FontFamily.Monospace, fontSize = 12.sp, modifier = Modifier.testTag("console"))
    }
}

@Composable
fun SettingsDialog(vm: PlaygroundViewModel, onDismiss: () -> Unit) {
    AlertDialog(
        onDismissRequest = onDismiss,
        confirmButton = { TextButton(onClick = onDismiss) { Text("Done") } },
        title = { Text("Settings") },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(12.dp)) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Text("Allow network", Modifier.weight(1f))
                    Switch(checked = vm.allowNetwork, onCheckedChange = vm::updateAllowNetwork, modifier = Modifier.testTag("allowNetwork"))
                }
                Text("Scripts run in the WakaWaka sandbox. Without this, http and ai calls are refused.",
                     style = MaterialTheme.typography.bodySmall, color = Color.Gray)
                OutlinedTextField(
                    value = vm.apiKey, onValueChange = vm::updateApiKey, label = { Text("Anthropic API key") },
                    singleLine = true, visualTransformation = PasswordVisualTransformation(),
                    modifier = Modifier.fillMaxWidth(),
                )
                Text("Used by the AI headlines example through the secret() host function. Kept in memory only, never saved.",
                     style = MaterialTheme.typography.bodySmall, color = Color.Gray)
                Text("WakaWaka ${Waka.version()}", style = MaterialTheme.typography.labelSmall, color = Color.Gray)
            }
        },
    )
}
