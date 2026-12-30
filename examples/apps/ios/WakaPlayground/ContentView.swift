import SwiftUI
import WakaKit

struct ContentView: View {
    @EnvironmentObject var model: PlaygroundModel
    @State private var showSettings = false

    var body: some View {
        NavigationStack {
            VStack(spacing: 0) {
                TextEditor(text: $model.code)
                    .font(.system(.footnote, design: .monospaced))
                    .autocorrectionDisabled()
                    .textInputAutocapitalization(.never)
                    .padding(.horizontal, 8)
                    .accessibilityIdentifier("editor")
                Divider()
                runBar
                ConsoleView(output: model.output)
            }
            .navigationTitle(model.selected?.title ?? "Waka Playground")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .navigationBarLeading) {
                    Menu {
                        ForEach(model.samples) { s in
                            Button(s.title) { model.select(s) }
                        }
                    } label: {
                        Label("Examples", systemImage: "list.bullet")
                    }
                    .accessibilityIdentifier("examples")
                }
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button { showSettings = true } label: { Image(systemName: "gearshape") }
                        .accessibilityIdentifier("settings")
                }
            }
            .sheet(isPresented: $showSettings) { SettingsView().environmentObject(model) }
        }
        .onAppear(perform: autorun)
    }

    private var runBar: some View {
        HStack {
            if model.running {
                Button(role: .destructive) { model.stop() } label: { Label("Stop", systemImage: "stop.fill") }
                    .buttonStyle(.borderedProminent)
                    .accessibilityIdentifier("stop")
                ProgressView().padding(.leading, 4)
            } else {
                Button { model.run() } label: { Label("Run", systemImage: "play.fill") }
                    .buttonStyle(.borderedProminent)
                    .accessibilityIdentifier("run")
            }
            Spacer()
            if let ms = model.lastDuration {
                Text(String(format: "%.1f ms", ms)).font(.caption).foregroundStyle(.secondary)
            }
            if model.allowNetwork { Image(systemName: "network").foregroundStyle(.secondary) }
        }
        .padding(.horizontal)
        .padding(.vertical, 8)
    }

    /// `-autorun <sample>` launch argument (used for screenshots and UI tests).
    private func autorun() {
        let args = ProcessInfo.processInfo.arguments
        guard let i = args.firstIndex(of: "-autorun"), i + 1 < args.count else { return }
        if args.contains("-allowNetwork") { model.allowNetwork = true }
        model.select(id: args[i + 1])
        model.run()
    }
}

struct ConsoleView: View {
    let output: [OutputChunk]

    var body: some View {
        ScrollViewReader { proxy in
            ScrollView {
                VStack(alignment: .leading, spacing: 2) {
                    if output.isEmpty {
                        Text("Output appears here.").foregroundStyle(.gray)
                    }
                    ForEach(output) { chunk in
                        Text(chunk.text)
                            .foregroundStyle(color(chunk.kind))
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .textSelection(.enabled)
                            .id(chunk.id)
                    }
                }
                .font(.system(.footnote, design: .monospaced))
                .padding(10)
            }
            .onChange(of: output.count) { _ in
                if let last = output.last { proxy.scrollTo(last.id, anchor: .bottom) }
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background(Color(red: 0.11, green: 0.12, blue: 0.14))
        .accessibilityIdentifier("console")
    }

    private func color(_ k: OutputChunk.Kind) -> Color {
        switch k {
        case .stdout: return Color(white: 0.92)
        case .stderr: return .orange
        case .result: return .green
        case .error: return Color(red: 1, green: 0.45, blue: 0.45)
        }
    }
}

struct SettingsView: View {
    @EnvironmentObject var model: PlaygroundModel
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    Toggle("Allow network", isOn: $model.allowNetwork)
                        .accessibilityIdentifier("allowNetwork")
                } footer: {
                    Text("Scripts run in the WakaWaka sandbox. Without this, http and ai calls are refused.")
                }
                Section {
                    SecureField("sk-ant-…", text: $model.apiKey)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                } header: {
                    Text("Anthropic API key")
                } footer: {
                    Text("Used by the AI headlines example through the secret() host function. Kept in memory only, never saved.")
                }
                Section("About") {
                    LabeledContent("WakaWaka", value: Waka.version)
                    Link("Documentation", destination: URL(string: "https://vernallworks.com/docs-wakawaka.php")!)
                }
                if let e = model.setupError {
                    Section("Error") { Text(e).foregroundStyle(.red) }
                }
            }
            .navigationTitle("Settings")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar { Button("Done") { dismiss() } }
        }
    }
}
