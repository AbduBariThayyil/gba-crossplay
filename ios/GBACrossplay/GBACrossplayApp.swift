import SwiftUI

extension Notification.Name {
    static let openGbaROMURL = Notification.Name("openGbaROMURL")
}

@main
struct GBACrossplayApp: App {
    @Environment(\.scenePhase) private var scenePhase

    var body: some Scene {
        WindowGroup {
            ContentView()
                .preferredColorScheme(.dark)
                .onOpenURL { url in
                    NotificationCenter.default.post(name: .openGbaROMURL, object: url)
                }
                .onChange(of: scenePhase) { phase in
                    if phase == .background || phase == .inactive {
                        EmulatorBridge.shared.savePersistenceSnapshotAsync()
                    }
                }
        }
    }
}
