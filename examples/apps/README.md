# Waka Playground: sample iOS and Android apps

Two small apps that embed the WakaWaka interpreter through `libwaka`. One is SwiftUI on iOS using the `WakaKit` package, the other Jetpack Compose on Android using the AAR. They look and behave the same:

- A code editor with eight built-in examples (`samples/*.wk`, shared by both apps).
- **Run** executes the script in the WakaWaka sandbox on a background thread. Output streams live into a console, and the result or error appears at the end.
- **Stop** interrupts a running script.
- **Settings** has an *Allow network* switch (off by default) and an Anthropic API key, kept in memory only, for the AI example.

The apps expose three **host functions** to scripts, written in Swift or Kotlin:

| Function | Returns |
|---|---|
| `device()` | `{platform, model, os_version, app_version}` |
| `documentsDir()` | The app's private documents folder, the one folder scripts may write to |
| `secret("anthropic")` | The API key from Settings, so it never appears in a script |

| Example | Shows |
|---|---|
| Hello | Output, values, the last expression as the result |
| Data & structs | Structs, maps, `match`, the pipe operator, f-string formatting |
| Device info | Calling a host function |
| Files in the app sandbox | Writing and reading a file in the app's documents folder |
| Sandbox says no | Reading `/etc/hosts` fails with a `permission` error |
| Web request | `http.get` through URLSession / HttpURLConnection (turn on *Allow network*) |
| AI headlines agent | `ai.agent` with an RSS tool; Claude picks the top five headlines (network + API key) |
| Stop a runaway script | An endless loop for the Stop button |

## iOS (`ios/`)

Requirements: Xcode 15+, iOS 16+, and [XcodeGen](https://github.com/yonaskolb/XcodeGen) (`brew install xcodegen`).

1. Get `CWaka.xcframework`: unzip `WakaKit-<version>.zip` from the [releases](https://github.com/Vern-AllWorks-LLC/wakawaka/releases) and copy its `CWaka.xcframework` into `bindings/swift/`. Alternatively, run `scripts/build-apple.sh` and copy `build/apple/CWaka.xcframework` there.
2. `cd examples/apps/ios && xcodegen generate && open WakaPlayground.xcodeproj`
3. Pick a simulator and press Run. For a device, choose your team under *Signing & Capabilities*.

Tests: `xcodebuild test -scheme WakaPlayground -destination 'platform=iOS Simulator,name=iPhone 16'`. This runs unit tests for every offline example plus UI tests for Run and Stop.

## Android (`android/`)

Requirements: Android Studio (or JDK 17 + Android SDK 35), Android 7+ device or emulator.

1. Put the library in `app/libs/`: download `waka-<version>-android.aar` from the releases (or build it with `scripts/build-android-lib.sh`) and save it as `app/libs/waka.aar`.
2. Open `examples/apps/android` in Android Studio and press Run, or build from the command line with `./gradlew assembleDebug`.

Tests: `./gradlew connectedDebugAndroidTest` runs runner tests for every offline example plus Compose UI tests for Run and Stop.

Launch with an example already running (both platforms): `adb shell am start -n com.vernallworks.wakaplayground/.MainActivity -e autorun data` on Android, or `xcrun simctl launch booted com.vernallworks.wakaplayground -autorun data` on iOS.

CI builds both apps on every push, runs their tests on the iOS simulator and an Android emulator, and uploads screenshots as build artifacts.
