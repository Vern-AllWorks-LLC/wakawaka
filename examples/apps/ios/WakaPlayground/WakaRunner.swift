import Foundation
import UIKit
import WakaKit

/// A bundled example script.
struct Sample: Identifiable, Hashable {
    let id: String      // file name without extension, e.g. "01-hello"
    let title: String
    let code: String

    static let titles = [
        "hello": "Hello", "data": "Data & structs", "device": "Device info (host function)",
        "files": "Files in the app sandbox", "sandbox": "Sandbox says no", "web": "Web request",
        "headlines": "AI headlines agent", "stop": "Stop a runaway script",
    ]

    /// Loads samples/*.wk from the app bundle, sorted by file name.
    static func loadAll(bundle: Bundle = .main) -> [Sample] {
        guard let dir = bundle.url(forResource: "samples", withExtension: nil),
              let files = try? FileManager.default.contentsOfDirectory(at: dir, includingPropertiesForKeys: nil) else { return [] }
        return files.filter { $0.pathExtension == "wk" }
            .sorted { $0.lastPathComponent < $1.lastPathComponent }
            .compactMap { url in
                guard let code = try? String(contentsOf: url, encoding: .utf8) else { return nil }
                let id = url.deletingPathExtension().lastPathComponent
                let key = id.split(separator: "-").dropFirst().joined(separator: "-")
                return Sample(id: id, title: titles[key] ?? key.capitalized, code: code)
            }
    }
}

/// Owns the WakaWaka session and the host functions scripts can call. Not tied to the UI.
final class WakaRunner {
    private(set) var waka: Waka
    private let lock = NSLock()
    private var apiKey: String?
    let documentsDir: URL
    let allowNetwork: Bool

    init(allowNetwork: Bool) throws {
        self.allowNetwork = allowNetwork
        documentsDir = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        Waka.useURLSession()
        waka = try Waka(config: .init(allowNetwork: allowNetwork, writeDirectories: [documentsDir], timeout: 120))
        let docs = documentsDir.path
        try waka.register("device") { _ in
            [
                "platform": "iOS",
                "model": DeviceInfo.model,
                "os_version": DeviceInfo.osVersion,
                "app_version": Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? "?",
            ]
        }
        try waka.register("documentsDir") { _ in docs }
        try waka.register("secret") { [weak self] args in
            guard let self = self, args.first as? String == "anthropic" else { return nil }
            self.lock.lock(); defer { self.lock.unlock() }
            return self.apiKey
        }
    }

    /// The key is kept in memory only.
    func setAPIKey(_ key: String?) {
        lock.lock(); defer { lock.unlock() }
        apiKey = (key?.isEmpty ?? true) ? nil : key
    }

    /// Runs code in a fresh session state. Blocks: call it off the main thread.
    func run(_ code: String, onOutput: @escaping (Int, String) -> Void) -> WakaResult {
        waka.reset()
        waka.onOutput(onOutput)
        defer { waka.onOutput(nil) }
        return waka.eval(code)
    }

    func stop() { waka.interrupt() }
}

/// Device details read once on the main thread (UIKit is main-thread only).
enum DeviceInfo {
    static var model = "iPhone"
    static var osVersion = "?"

    static func capture() {
        model = UIDevice.current.model
        osVersion = UIDevice.current.systemName + " " + UIDevice.current.systemVersion
        var sys = utsname()
        uname(&sys)
        let machine = withUnsafeBytes(of: &sys.machine) { String(decoding: $0.prefix(while: { $0 != 0 }), as: UTF8.self) }
        if !machine.isEmpty { model += " (\(machine))" }
    }
}
