// swift-tools-version:5.9
// WakaKit: WakaWaka for iOS and macOS apps.
// Copyright (c) 2025-2026 Vern AllWorks LLC (vernallworks.com). MIT License.
// CWaka.xcframework is built by scripts/build-apple.sh (release asset WakaKit-<version>.zip includes it).
import PackageDescription

let package = Package(
    name: "WakaKit",
    platforms: [.iOS(.v13), .macOS(.v11)],
    products: [.library(name: "WakaKit", targets: ["WakaKit"])],
    targets: [
        .binaryTarget(name: "CWaka", path: "CWaka.xcframework"),
        .target(name: "WakaKit", dependencies: ["CWaka"]),
        .testTarget(name: "WakaKitTests", dependencies: ["WakaKit"]),
    ]
)
