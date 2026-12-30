import XCTest
import WakaKit
@testable import WakaPlayground

/// Runs the bundled example scripts through the same runner the app uses.
final class WakaPlaygroundTests: XCTestCase {
    var runner: WakaRunner!
    var samples: [Sample] = []

    override func setUpWithError() throws {
        runner = try WakaRunner(allowNetwork: false)
        samples = Sample.loadAll()
    }

    private func run(_ id: String) -> (WakaResult, String) {
        guard let s = samples.first(where: { $0.id.hasSuffix(id) }) else { XCTFail("no sample \(id)"); return (WakaResult(json: "{}"), "") }
        var out = ""
        let lock = NSLock()
        let r = runner.run(s.code) { _, t in lock.lock(); out += t; lock.unlock() }
        return (r, out)
    }

    func testSamplesAreBundled() {
        XCTAssertEqual(samples.count, 8)
        XCTAssertEqual(samples.first?.title, "Hello")
    }

    func testHello() {
        let (r, out) = run("hello")
        XCTAssertTrue(r.ok, r.json)
        XCTAssertEqual(r.valueJSON as? Int, 55)
        XCTAssertTrue(out.contains("Hello from Waka Playground!"))
    }

    func testData() {
        let (r, out) = run("data")
        XCTAssertTrue(r.ok, r.json)
        XCTAssertTrue(out.contains("Over 15: [Book, Taxi]"))
    }

    func testDeviceHostFunction() {
        let (r, out) = run("device")
        XCTAssertTrue(r.ok, r.json)
        XCTAssertEqual((r.valueJSON as? [String: Any])?["platform"] as? String, "iOS")
        XCTAssertTrue(out.contains("Platform:    iOS"))
    }

    func testFilesInDocuments() {
        let (r, _) = run("files")
        XCTAssertTrue(r.ok, r.json)
        XCTAssertGreaterThanOrEqual(r.valueJSON as? Int ?? 0, 1)
        XCTAssertTrue(FileManager.default.fileExists(atPath: runner.documentsDir.appendingPathComponent("notes.txt").path))
    }

    func testSandboxRefusesSystemFiles() {
        let (r, _) = run("sandbox")
        XCTAssertEqual(r.error?.kind, "permission")
    }

    func testNetworkNeedsPermission() {
        let (r, _) = run("web")
        XCTAssertEqual(r.error?.kind, "permission")
    }

    func testHeadlinesNeedsKey() throws {
        let net = try WakaRunner(allowNetwork: true)
        let s = samples.first { $0.id.hasSuffix("headlines") }!
        let r = net.run(s.code) { _, _ in }
        XCTAssertTrue(r.error?.message.contains("API key") ?? false, r.json)
    }

    func testStop() {
        let s = samples.first { $0.id.hasSuffix("stop") }!
        let done = expectation(description: "stopped")
        var result: WakaResult?
        DispatchQueue.global().async {
            result = self.runner.run(s.code) { _, _ in }
            done.fulfill()
        }
        Thread.sleep(forTimeInterval: 0.5)
        runner.stop()
        wait(for: [done], timeout: 10)
        XCTAssertEqual(result?.error?.kind, "interrupted")
    }
}
