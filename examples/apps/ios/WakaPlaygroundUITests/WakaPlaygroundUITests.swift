import XCTest

final class WakaPlaygroundUITests: XCTestCase {
    override func setUp() { continueAfterFailure = false }

    func testRunHello() {
        let app = XCUIApplication()
        app.launch()
        app.buttons["run"].tap()
        let line = app.staticTexts.containing(NSPredicate(format: "label CONTAINS %@", "Hello from Waka Playground!")).firstMatch
        XCTAssertTrue(line.waitForExistence(timeout: 15))
        XCTAssertTrue(app.staticTexts.containing(NSPredicate(format: "label CONTAINS %@", "→ 55")).firstMatch.waitForExistence(timeout: 5))
        attach(app, "hello")
    }

    func testStopButton() {
        let app = XCUIApplication()
        app.launchArguments = ["-autorun", "stop"]
        app.launch()
        let stop = app.buttons["stop"]
        XCTAssertTrue(stop.waitForExistence(timeout: 10))
        sleep(1)
        stop.tap()
        let err = app.staticTexts.containing(NSPredicate(format: "label CONTAINS %@", "interrupted")).firstMatch
        XCTAssertTrue(err.waitForExistence(timeout: 10))
        XCTAssertTrue(app.buttons["run"].waitForExistence(timeout: 5))
        attach(app, "stopped")
    }

    private func attach(_ app: XCUIApplication, _ name: String) {
        let a = XCTAttachment(screenshot: app.screenshot())
        a.name = name
        a.lifetime = .keepAlways
        add(a)
    }
}
