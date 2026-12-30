import Foundation
import XCTest
@testable import WakaKit

final class WakaKitTests: XCTestCase {
    func testEvalAndState() throws {
        let w = try Waka()
        XCTAssertEqual(w.eval("let x = 6 * 7; x").valueJSON as? Int, 42)
        XCTAssertEqual(try w.value("x + 1") as? Int, 43)
        let r = w.eval("println(\"hi\"); [1, 2.5, \"s\", true, none]")
        XCTAssertEqual(r.stdout, "hi\n")
        let list = r.valueJSON as? [Any]
        XCTAssertEqual(list?.count, 5)
        XCTAssertEqual(list?[2] as? String, "s")
        XCTAssertTrue(list?[4] is NSNull)
        XCTAssertEqual(try w.value("\"héllo 🌍 世界\".len()") as? Int, 10)
        XCTAssertEqual(try w.value("\"🌍\" + \"✓\"") as? String, "🌍✓")
    }

    func testErrors() throws {
        let w = try Waka()
        let r = w.eval("[1][3]")
        XCTAssertFalse(r.ok)
        XCTAssertEqual(r.error?.kind, "index")
        XCTAssertEqual(w.eval("let = ;").error?.kind, "syntax")
        XCTAssertThrowsError(try w.value("panic(\"no\")"))
    }

    func testHostFunctions() throws {
        let w = try Waka()
        try w.register("add") { args in (args[0] as! Int) + (args[1] as! Int) }
        try w.register("device") { _ in ["model": "iPhone", "battery": 0.8] }
        try w.register("fails") { _ in throw WakaError(kind: "host", message: "sensor offline", line: 0, column: 0) }
        try w.register("echo") { args in args }
        XCTAssertEqual(try w.value("add(20, 22)") as? Int, 42)
        XCTAssertEqual(try w.value("device().model") as? String, "iPhone")
        XCTAssertTrue(w.eval("fails()").error?.message.contains("sensor offline") ?? false)
        let e = try w.value("echo(\"🚀\", unit: \"ü\")") as? [Any]
        XCTAssertEqual(e?[0] as? String, "🚀")
        XCTAssertEqual((e?[1] as? [String: Any])?["unit"] as? String, "ü")
        XCTAssertThrowsError(try w.register("bad name") { _ in nil })
        w.reset()
        XCTAssertEqual(w.eval("x").error?.kind, "name")
        XCTAssertEqual(try w.value("add(1, 2)") as? Int, 3)
    }

    func testOutputHandler() throws {
        let w = try Waka()
        var seen = ""
        w.onOutput { stream, text in seen += "\(stream)\(text)" }
        w.eval("print(\"a\"); eprint(\"b\")")
        w.onOutput(nil)
        XCTAssertEqual(seen, "0a1b")
    }

    func testSandboxAndLimits() throws {
        let w = try Waka()
        XCTAssertEqual(w.eval("$`echo hi`").error?.kind, "permission")
        XCTAssertEqual(w.eval("http.get(\"https://example.com\")").error?.kind, "permission")
        XCTAssertEqual(w.eval("fs.read(\"/etc/hosts\")").error?.kind, "permission")
        XCTAssertEqual(try w.value("let p = os.tempDir() + \"/wakakit.txt\"; fs.write(p, \"ok\"); fs.read(p)") as? String, "ok")
        XCTAssertEqual(w.eval("while true { }", timeout: 0.3).error?.kind, "limit")

        let docs = FileManager.default.temporaryDirectory.appendingPathComponent("wakakit-docs-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: docs, withIntermediateDirectories: true)
        let scoped = try Waka(config: .init(writeDirectories: [docs]))
        XCTAssertEqual(try scoped.value("fs.write(\"\(docs.path)/a.txt\", \"saved\"); fs.read(\"\(docs.path)/a.txt\")") as? String, "saved")
    }

    func testInterrupt() throws {
        let w = try Waka()
        let done = expectation(description: "interrupted")
        var result: WakaResult?
        DispatchQueue.global().async {
            result = w.eval("var i = 0; while true { i += 1; }", timeout: 30)
            done.fulfill()
        }
        Thread.sleep(forTimeInterval: 0.3)
        w.interrupt()
        wait(for: [done], timeout: 10)
        XCTAssertEqual(result?.error?.kind, "interrupted")
    }

    func testHTTPHandlerAndAI() throws {
        Waka.setHTTPHandler { req in
            if req.url.hasSuffix("/v1/messages") {
                let body = """
                {"id":"m","type":"message","role":"assistant","model":"claude-opus-5-5",
                 "content":[{"type":"text","text":"Hi from Swift 👋"}],"stop_reason":"end_turn",
                 "usage":{"input_tokens":1,"output_tokens":1}}
                """
                return WakaHTTPResponse(status: 200, headers: ["content-type": "application/json"], body: Data(body.utf8))
            }
            if req.url.contains("fail") { throw URLError(.notConnectedToInternet) }
            let hs = req.headers.map { "\($0.name): \($0.value)" }.joined(separator: ";")
            return WakaHTTPResponse(status: 201, headers: ["X-Echo": req.method], body: Data("\(req.url)|\(hs)".utf8))
        }
        defer { Waka.setHTTPHandler(nil) }
        let w = try Waka(config: .init(allowNetwork: true))
        let r = try w.value("let r = http.get(\"https://example.test/a\", headers: {\"X-K\": \"v\"}); [r.status, r.body, r.headers[\"x-echo\"]]") as? [Any]
        XCTAssertEqual(r?[0] as? Int, 201)
        XCTAssertEqual(r?[1] as? String, "https://example.test/a|X-K: v")
        XCTAssertEqual(r?[2] as? String, "GET")
        XCTAssertNotNil(w.eval("http.get(\"https://fail.test/\")").error)
        XCTAssertEqual(try w.value("ai.configure(api_key: \"k\"); ai.complete(\"hi\").text") as? String, "Hi from Swift 👋")
    }

    func testURLSession() throws {
        guard ProcessInfo.processInfo.environment["WAKA_TEST_NETWORK"] != nil else { throw XCTSkip("set WAKA_TEST_NETWORK=1") }
        Waka.useURLSession()
        defer { Waka.setHTTPHandler(nil) }
        let w = try Waka(config: .init(allowNetwork: true))
        XCTAssertEqual(try w.value("http.get(\"https://example.com/\").status", timeout: 30) as? Int, 200)
    }

    func testTemporaryDirectory() throws {
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("wakakit-tmp")
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)   // the override is process-wide
        let w = try Waka(config: .init(temporaryDirectory: dir))
        XCTAssertEqual(try w.value("os.tempDir()") as? String, dir.path)
    }

    func testCheckAndFormat() {
        XCTAssertTrue(Waka.check("let a = 1; a = 2;").contains("immutable-assign"))
        XCTAssertEqual(Waka.format("fn f(a,b){return a+b;}"), "fn f(a, b) {\n    return a + b;\n}\n")
        XCTAssertNil(Waka.format("fn ("))
        XCTAssertFalse(Waka.version.isEmpty)
    }
}
