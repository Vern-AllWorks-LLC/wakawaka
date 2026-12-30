// WakaKit: run WakaWaka code inside an iOS or macOS app.
// Copyright (c) 2025-2026 Vern AllWorks LLC (vernallworks.com). MIT License.
//
//     Waka.useURLSession()                       // http and ai modules go through URLSession
//     let waka = try Waka(config: .init(allowNetwork: true))
//     let r = waka.eval("let x = 6 * 7; x")
//     r.valueJSON as? Int                         // 42
//
// Every call blocks until the interpreter is done; run long scripts off the main thread.

import CWaka
import Foundation

/// An error reported by WakaWaka code or by the library.
public struct WakaError: Error, CustomStringConvertible {
    public let kind: String
    public let message: String
    public let line: Int
    public let column: Int
    public var description: String { line > 0 ? "\(kind) error at \(line):\(column): \(message)" : "\(kind) error: \(message)" }
}

/// The result of `Waka.eval`.
public struct WakaResult {
    /// true when the code ran without an error.
    public let ok: Bool
    /// The value of the last expression as WakaWaka prints it (repr), or nil.
    public let value: String?
    /// The value of the last expression decoded from JSON (Int, Double, String, Bool, NSNull, [Any], [String: Any]), or nil.
    public let valueJSON: Any?
    public let stdout: String
    public let stderr: String
    public let error: WakaError?
    public let durationMs: Double
    /// true when output was cut at `Config.maxOutput`.
    public let truncated: Bool
    /// The raw JSON returned by libwaka.
    public let json: String

    /// Parses a result JSON string as returned by libwaka (useful for results stored or sent elsewhere).
    public init(json: String) {
        self.json = json
        let o = (try? JSONSerialization.jsonObject(with: Data(json.utf8), options: [.fragmentsAllowed])) as? [String: Any] ?? [:]
        ok = o["ok"] as? Bool ?? false
        value = o["value"] as? String
        let vj = o["value_json"]
        valueJSON = (vj == nil || (vj is NSNull && o["value"] is NSNull)) ? nil : vj
        stdout = o["stdout"] as? String ?? ""
        stderr = o["stderr"] as? String ?? ""
        if let e = o["error"] as? [String: Any] {
            error = WakaError(kind: e["kind"] as? String ?? "error", message: e["message"] as? String ?? "",
                              line: e["line"] as? Int ?? 0, column: e["col"] as? Int ?? 0)
        } else {
            error = nil
        }
        durationMs = o["duration_ms"] as? Double ?? 0
        truncated = o["truncated"] as? Bool ?? false
    }
}

/// An HTTP request made by WakaWaka code (http and ai modules).
public struct WakaHTTPRequest {
    public let method: String
    public let url: String
    public let headers: [(name: String, value: String)]
    public let body: Data?
    public let timeout: TimeInterval
}

/// The response returned by an HTTP handler.
public struct WakaHTTPResponse {
    public var status: Int
    public var headers: [String: String]
    public var body: Data
    public init(status: Int, headers: [String: String] = [:], body: Data = Data()) {
        self.status = status
        self.headers = headers
        self.body = body
    }
}

private final class HostBox {
    let name: String
    let fn: ([Any]) throws -> Any?
    init(name: String, fn: @escaping ([Any]) throws -> Any?) { self.name = name; self.fn = fn }
}

private final class OutputBox {
    let fn: (Int, String) -> Void
    init(_ fn: @escaping (Int, String) -> Void) { self.fn = fn }
}

private final class HTTPBox {
    let fn: (WakaHTTPRequest) throws -> WakaHTTPResponse
    init(_ fn: @escaping (WakaHTTPRequest) throws -> WakaHTTPResponse) { self.fn = fn }
}

private func errorText(_ error: Error) -> String {
    (error as? LocalizedError)?.errorDescription ?? String(describing: error)
}

/// A WakaWaka interpreter session. Variables and functions persist across `eval` calls.
public final class Waka {
    /// Sandbox and limits. The sandbox is on by default: no shell, network, foreign-function
    /// interop or environment variables, and files only in the listed directories and the temp directory.
    public struct Config {
        public var sandbox: Bool
        public var allowNetwork: Bool
        public var allowShell: Bool
        public var allowFFI: Bool
        public var allowEnvironment: Bool
        public var readDirectories: [URL]
        public var writeDirectories: [URL]
        /// Scratch directory for os.tempDir() (process-wide). nil uses the app's temporary directory.
        public var temporaryDirectory: URL?
        /// Default seconds per eval (0 = none).
        public var timeout: TimeInterval
        public var maxMemory: Int
        public var maxOutput: Int
        public var maxSteps: Int

        public init(sandbox: Bool = true, allowNetwork: Bool = false, allowShell: Bool = false,
                    allowFFI: Bool = false, allowEnvironment: Bool = false,
                    readDirectories: [URL] = [], writeDirectories: [URL] = [], temporaryDirectory: URL? = nil,
                    timeout: TimeInterval = 0, maxMemory: Int = 0, maxOutput: Int = 0, maxSteps: Int = 0) {
            self.sandbox = sandbox
            self.allowNetwork = allowNetwork
            self.allowShell = allowShell
            self.allowFFI = allowFFI
            self.allowEnvironment = allowEnvironment
            self.readDirectories = readDirectories
            self.writeDirectories = writeDirectories
            self.temporaryDirectory = temporaryDirectory
            self.timeout = timeout
            self.maxMemory = maxMemory
            self.maxOutput = maxOutput
            self.maxSteps = maxSteps
        }
    }

    private let vm: OpaquePointer
    private var hostBoxes: [HostBox] = []
    private var outputBox: OutputBox?
    private static var httpBox: HTTPBox?

    public init(config: Config = Config()) throws {
        var c = waka_config()
        waka_config_init(&c)
        c.sandbox = config.sandbox ? 1 : 0
        c.allow_net = config.allowNetwork ? 1 : 0
        c.allow_shell = config.allowShell ? 1 : 0
        c.allow_ffi = config.allowFFI ? 1 : 0
        c.allow_env = config.allowEnvironment ? 1 : 0
        c.timeout = config.timeout
        c.max_memory = config.maxMemory
        c.max_output = config.maxOutput
        c.max_steps = Int64(config.maxSteps)
        let rd: [UnsafePointer<CChar>?] = config.readDirectories.map { UnsafePointer(strdup($0.path)) }
        let wd: [UnsafePointer<CChar>?] = config.writeDirectories.map { UnsafePointer(strdup($0.path)) }
        defer {
            rd.forEach { free(UnsafeMutablePointer(mutating: $0)) }
            wd.forEach { free(UnsafeMutablePointer(mutating: $0)) }
        }
        let td = config.temporaryDirectory.map { strdup($0.path) } ?? nil
        defer { free(td) }
        c.temp_dir = UnsafePointer(td)
        let made: OpaquePointer? = rd.withUnsafeBufferPointer { r in
            wd.withUnsafeBufferPointer { w in
                c.read_dirs = r.baseAddress
                c.n_read_dirs = Int32(r.count)
                c.write_dirs = w.baseAddress
                c.n_write_dirs = Int32(w.count)
                return waka_new(&c)
            }
        }
        guard let vm = made else { throw WakaError(kind: "internal", message: "could not create an interpreter", line: 0, column: 0) }
        self.vm = vm
    }

    deinit { waka_free(vm) }

    /// Run code in this session. `timeout` in seconds; 0 uses the config default.
    @discardableResult
    public func eval(_ code: String, timeout: TimeInterval = 0) -> WakaResult {
        guard let p = waka_eval(vm, code, timeout) else { return WakaResult(json: "{}") }
        defer { waka_string_free(p) }
        return WakaResult(json: String(cString: p))
    }

    /// Run code and return the decoded value, throwing on errors.
    public func value(_ code: String, timeout: TimeInterval = 0) throws -> Any? {
        let r = eval(code, timeout: timeout)
        if let e = r.error { throw e }
        return r.valueJSON
    }

    /// Expose a Swift function to WakaWaka code as the global `name`. It receives the arguments decoded
    /// from JSON (keyword arguments as a final `[String: Any]`) and returns a JSON-compatible value or nil.
    /// Throwing raises a WakaWaka runtime error. It runs on the interpreter thread.
    public func register(_ name: String, _ fn: @escaping ([Any]) throws -> Any?) throws {
        let box = HostBox(name: name, fn: fn)
        let rc = waka_register_function(vm, name, { user, args, isError in
            let box = Unmanaged<HostBox>.fromOpaque(user!).takeUnretainedValue()
            do {
                let text = args.map { String(cString: $0) } ?? "[]"
                let parsed = try JSONSerialization.jsonObject(with: Data(text.utf8), options: [.fragmentsAllowed]) as? [Any] ?? []
                guard let result = try box.fn(parsed), !(result is NSNull) else { return nil }
                let data = try JSONSerialization.data(withJSONObject: result, options: [.fragmentsAllowed])
                return strdup(String(decoding: data, as: UTF8.self))
            } catch {
                isError?.pointee = 1
                return strdup(errorText(error))
            }
        }, Unmanaged.passUnretained(box).toOpaque())
        if rc != 0 { throw WakaError(kind: "usage", message: "invalid function name \(name)", line: 0, column: 0) }
        hostBoxes.append(box)
    }

    /// Live stdout (stream 0) and stderr (stream 1). Called on the interpreter thread.
    public func onOutput(_ handler: ((Int, String) -> Void)?) {
        guard let handler = handler else {
            waka_set_output_handler(vm, nil, nil)
            outputBox = nil
            return
        }
        let box = OutputBox(handler)
        waka_set_output_handler(vm, { user, stream, data, len in
            let box = Unmanaged<OutputBox>.fromOpaque(user!).takeUnretainedValue()
            let text = data.map { String(decoding: UnsafeRawBufferPointer(start: $0, count: len), as: UTF8.self) } ?? ""
            box.fn(Int(stream), text)
        }, Unmanaged.passUnretained(box).toOpaque())
        outputBox = box
    }

    /// Stop the code currently running in this session (callable from any thread).
    public func interrupt() { waka_interrupt(vm) }

    /// Discard all variables and functions; registered Swift functions are kept.
    public func reset() { waka_reset(vm) }

    /// Static diagnostics as JSON, without running the code.
    public static func check(_ code: String) -> String { take(waka_check(code)) }

    /// Formatted source, or nil when the code has a syntax error.
    public static func format(_ code: String) -> String? {
        let o = (try? JSONSerialization.jsonObject(with: Data(take(waka_format(code)).utf8))) as? [String: Any]
        return o?["code"] as? String
    }

    public static var version: String { String(cString: waka_version()) }

    /// Handle every http:// and https:// request made by WakaWaka code (process-wide). nil removes it.
    public static func setHTTPHandler(_ handler: ((WakaHTTPRequest) throws -> WakaHTTPResponse)?) {
        guard let handler = handler else {
            waka_set_http_handler(nil, nil)
            httpBox = nil
            return
        }
        let box = HTTPBox(handler)
        httpBox = box
        waka_set_http_handler({ user, req, resp in
            let box = Unmanaged<HTTPBox>.fromOpaque(user!).takeUnretainedValue()
            let r = req!.pointee
            var headers: [(name: String, value: String)] = []
            for i in 0..<Int(r.n_headers) {
                guard let h = r.headers[i] else { continue }
                let line = String(cString: h)
                if let colon = line.firstIndex(of: ":") {
                    headers.append((String(line[..<colon]), line[line.index(after: colon)...].trimmingCharacters(in: .whitespaces)))
                }
            }
            let body = r.body.map { Data(bytes: $0, count: r.body_len) }
            let request = WakaHTTPRequest(method: String(cString: r.method), url: String(cString: r.url),
                                          headers: headers, body: body, timeout: r.timeout)
            do {
                let out = try box.fn(request)
                resp!.pointee.status = Int32(out.status)
                resp!.pointee.headers = strdup(out.headers.map { "\($0.key): \($0.value)\n" }.joined())
                let n = out.body.count
                let p = malloc(max(n, 1))!
                out.body.copyBytes(to: p.assumingMemoryBound(to: UInt8.self), count: n)
                resp!.pointee.body = p.assumingMemoryBound(to: CChar.self)
                resp!.pointee.body_len = n
                return 0
            } catch {
                resp!.pointee.error = strdup(errorText(error))
                return 1
            }
        }, Unmanaged.passUnretained(box).toOpaque())
    }

    /// Send WakaWaka's HTTP requests through URLSession (needed on iOS for the http and ai modules).
    public static func useURLSession(_ session: URLSession = .shared) {
        setHTTPHandler { req in
            guard let url = URL(string: req.url) else { throw WakaError(kind: "value", message: "bad URL \(req.url)", line: 0, column: 0) }
            var r = URLRequest(url: url)
            r.httpMethod = req.method
            r.timeoutInterval = req.timeout > 0 ? req.timeout : 120
            for h in req.headers { r.addValue(h.value, forHTTPHeaderField: h.name) }
            r.httpBody = req.body
            let done = DispatchSemaphore(value: 0)
            var result: Result<WakaHTTPResponse, Error> = .failure(WakaError(kind: "io", message: "no response", line: 0, column: 0))
            let task = session.dataTask(with: r) { data, response, error in
                if let error = error {
                    result = .failure(error)
                } else if let http = response as? HTTPURLResponse {
                    var hs: [String: String] = [:]
                    for (k, v) in http.allHeaderFields { hs[String(describing: k)] = String(describing: v) }
                    result = .success(WakaHTTPResponse(status: http.statusCode, headers: hs, body: data ?? Data()))
                }
                done.signal()
            }
            task.resume()
            done.wait()
            return try result.get()
        }
    }

    private static func take(_ p: UnsafeMutablePointer<CChar>?) -> String {
        guard let p = p else { return "" }
        defer { waka_string_free(p) }
        return String(cString: p)
    }
}
