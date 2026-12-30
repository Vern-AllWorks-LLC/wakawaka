import Foundation
import SwiftUI
import WakaKit

/// One chunk of console output.
struct OutputChunk: Identifiable {
    let id = UUID()
    let text: String
    let kind: Kind
    enum Kind { case stdout, stderr, result, error }
}

@MainActor
final class PlaygroundModel: ObservableObject {
    @Published var samples: [Sample] = []
    @Published var selected: Sample?
    @Published var code = ""
    @Published var output: [OutputChunk] = []
    @Published var running = false
    @Published var lastDuration: Double?
    @Published var allowNetwork = false { didSet { if allowNetwork != oldValue { makeRunner() } } }
    @Published var apiKey = "" { didSet { runner?.setAPIKey(apiKey) } }
    @Published var setupError: String?

    private var runner: WakaRunner?
    private let maxOutput = 60_000

    init() {
        DeviceInfo.capture()
        samples = Sample.loadAll()
        select(samples.first)
        makeRunner()
    }

    private func makeRunner() {
        do {
            runner = try WakaRunner(allowNetwork: allowNetwork)
            runner?.setAPIKey(apiKey)
            setupError = nil
        } catch {
            setupError = String(describing: error)
        }
    }

    func select(_ sample: Sample?) {
        guard let sample = sample else { return }
        selected = sample
        code = sample.code
        output = []
        lastDuration = nil
    }

    func select(id: String) {
        if let s = samples.first(where: { $0.id == id || $0.id.hasSuffix("-" + id) }) { select(s) }
    }

    func run() {
        guard let runner = runner, !running else { return }
        running = true
        output = []
        lastDuration = nil
        let code = self.code
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let result = runner.run(code) { stream, text in
                DispatchQueue.main.async { self?.append(text, stream == 0 ? .stdout : .stderr) }
            }
            DispatchQueue.main.async { self?.finish(result) }
        }
    }

    func stop() { runner?.stop() }

    private func append(_ text: String, _ kind: OutputChunk.Kind) {
        if output.reduce(0, { $0 + $1.text.count }) > maxOutput { return }
        if let last = output.last, last.kind == kind {
            output[output.count - 1] = OutputChunk(text: last.text + text, kind: kind)
        } else {
            output.append(OutputChunk(text: text, kind: kind))
        }
    }

    private func finish(_ r: WakaResult) {
        running = false
        lastDuration = r.durationMs
        if let e = r.error {
            let at = e.line > 0 ? " (line \(e.line))" : ""
            output.append(OutputChunk(text: "\(e.kind) error\(at): \(e.message)", kind: .error))
        } else if let v = r.value, v != "none" {
            output.append(OutputChunk(text: "→ \(v)", kind: .result))
        }
    }
}
