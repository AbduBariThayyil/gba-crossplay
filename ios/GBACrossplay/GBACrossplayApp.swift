import SwiftUI

extension Notification.Name {
    static let openGbaROMURL = Notification.Name("openGbaROMURL")
}

@main
struct GBACrossplayApp: App {
    var body: some Scene {
        WindowGroup {
            ContentView()
                .preferredColorScheme(.dark)
                .onOpenURL { url in
                    NotificationCenter.default.post(name: .openGbaROMURL, object: url)
                }
        }
    }
}
