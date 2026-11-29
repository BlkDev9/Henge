import UIKit

/// The Home Screen's quick actions (touch and hold Henge's icon). While a Mac runs there is one, Pause Mac: the way to
/// pause it when the session's controls are hidden. It opens Henge, which pauses and saves the Mac (InstantResume) and
/// goes back to the Macs, where Resume picks it up.
enum QuickActions {
    static let pauseType = "henge.pause-mac"
    /// Posted on the main thread when Pause Mac is chosen; the running session pauses its Mac.
    static let pauseRequested = Notification.Name("henge.quickActions.pauseRequested")

    /// While `mac` runs.
    static func offerPause(for mac: VirtualMac) {
        UIApplication.shared.shortcutItems = [
            UIApplicationShortcutItem(type: pauseType, localizedTitle: "Pause Mac", localizedSubtitle: mac.name,
                                      icon: UIApplicationShortcutIcon(systemImageName: "pause.circle"), userInfo: nil),
        ]
    }

    /// No Mac running (also at launch: iOS keeps the last list even after Henge was closed with a Mac running).
    static func clear() {
        if UIApplication.shared.shortcutItems?.isEmpty == false { UIApplication.shared.shortcutItems = [] }
    }

    /// Whether Henge knows the action. Chosen with no Mac running (Henge was closed meanwhile), there is nothing to do.
    @discardableResult
    static func perform(_ item: UIApplicationShortcutItem) -> Bool {
        guard item.type == pauseType else { return false }
        HengeLog.log("app", "Home Screen action: Pause Mac (Mac state \(henge_vm_state()))")
        NotificationCenter.default.post(name: pauseRequested, object: nil)
        return true
    }
}

/// The app's own window scene. SwiftUI still makes and owns its window (so this leaves scene(_:willConnectTo:) alone);
/// it only takes the quick actions chosen while Henge runs, which reach a scene delegate and nothing else in the
/// SwiftUI lifecycle. One chosen while Henge was not running comes with the launch, when there is no Mac to pause.
final class HengeSceneDelegate: UIResponder, UIWindowSceneDelegate {
    func windowScene(_ windowScene: UIWindowScene, performActionFor shortcutItem: UIApplicationShortcutItem,
                     completionHandler: @escaping (Bool) -> Void) {
        completionHandler(QuickActions.perform(shortcutItem))
    }
}
