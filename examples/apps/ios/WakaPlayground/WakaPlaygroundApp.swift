import SwiftUI

@main
struct WakaPlaygroundApp: App {
    @StateObject private var model = PlaygroundModel()

    var body: some Scene {
        WindowGroup {
            ContentView()
                .environmentObject(model)
        }
    }
}
