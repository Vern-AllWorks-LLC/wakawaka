# WakaKit — WakaWaka for iOS and macOS apps

WakaKit embeds the WakaWaka interpreter in an iOS (13+) or macOS (11+) app. Each `Waka` session runs code in the built-in sandbox. Swift functions can be exposed to scripts, and the `http` and `ai` modules can go through `URLSession`.

## Install

Download `WakaKit-<version>.zip` from the [GitHub release](https://github.com/Vern-AllWorks-LLC/wakawaka/releases) or <https://vernallworks.com/downloads.php> and unzip it. Then add the `WakaKit` folder to your Xcode project as a local package (**File → Add Package Dependencies… → Add Local…**). The package contains `CWaka.xcframework`, the C library for devices, the simulator and macOS.

## Use

```swift
import WakaKit

Waka.useURLSession()   // let scripts use the network through URLSession (needed for http and ai)

let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
let waka = try Waka(config: .init(allowNetwork: true, writeDirectories: [docs], timeout: 30))

try waka.register("appVersion") { _ in Bundle.main.infoDictionary?["CFBundleShortVersionString"] }

let result = waka.eval("""
    let v = appVersion();
    println(f"Running in app version {v}");
    [1, 2, 3].map(|n| n * n)
    """)
print(result.stdout, result.valueJSON as? [Int] ?? [])
```

- `eval` blocks until the code finishes. Run long scripts on a background queue, and call `interrupt()` from any thread to stop one.
- `register` callbacks and `onOutput` handlers run on the interpreter's own thread. Hop to the main queue before touching UIKit.
- Shell commands are not available on iOS: apps may not start other programs.

See the full API in `Sources/WakaKit/Waka.swift`. The C API underneath is in `libwaka.h`.
