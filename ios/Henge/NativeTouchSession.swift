import Foundation
import Observation

/// Negotiates the optional guest companion. Trackpad remains the default and fallback.
@MainActor @Observable
final class NativeTouchSession {
    var requested = false {
        didSet { defaults.set(requested, forKey: Self.key) }
    }
    private(set) var ready = false
    private(set) var status: Int32 = 0
    /// The guest helper's own words about the last failure: which of its setup phases
    /// gave up is the one thing a status number cannot say.
    private(set) var lastFailure = ""
    /// The switch's key, also read directly by Settings's toggle.
    static let key = "nativeTouchRequested"
    /// A setup that runs out of time is tried again this many times: the Mac has to
    /// enumerate the USB device inside the helper's window, and an emulated macOS
    /// that is busy can miss it once. Permission and version failures are not retried.
    private static let setupRetries = 3
    private let defaults: UserDefaults
    private let now: () -> TimeInterval
    private var attempted = false
    private var wasActive = false
    private var retryAfter: TimeInterval?
    private var retries = 0
    /// What the log has already been told, so a status that does not change is said once.
    private var toldStatus: Int32 = -1
    private var toldRequest: Bool?

    init(defaults: UserDefaults = .standard,
         now: @escaping () -> TimeInterval = { ProcessInfo.processInfo.systemUptime }) {
        self.defaults = defaults
        self.now = now
        requested = defaults.bool(forKey: Self.key)
        // The companion travels in the app bundle, and the helper update command installs it
        // from there. Without it the Mac's helper has nothing to launch, and nothing else says so.
        let package = Bundle.main.path(forResource: "henge-touch-agent.tar", ofType: "gz")
        HengeLog.log("input", "native touch: requested \(requested), helper package \(package == nil ? "missing" : "present")")
    }

    func changedRequest() {
        stop()
        status = 0
        retries = 0
        HengeLog.log("input", "native touch: \(requested ? "on" : "off")")
    }

    func poll(active: Bool, helperRunning: Bool) {
        // The switch now lives in Settings, not beside this session: read what it stored, and
        // a change made while the Mac runs acts like a toggle here.
        if defaults.bool(forKey: Self.key) != requested {
            requested = defaults.bool(forKey: Self.key)
            changedRequest()
        }
        let wantsInput = requested && active
        if !wantsInput {
            if wasActive { stop() }
            wasActive = false
            return
        }
        wasActive = true
        // Booting the guest can take much longer than the negotiation timeout.
        guard helperRunning else {
            if attempted { stop() }
            wasActive = true
            status = 1
            logStatus(status, "the Mac's sharing helper is not connected")
            return
        }
        if let retryAfter {
            guard now() >= retryAfter else { return }
            self.retryAfter = nil
            attempted = false
        }
        if !attempted {
            attempted = true
            let epoch = hv_native_touch_enable(1)
            HengeLog.log("input", "Asked the Mac's helper, epoch \(epoch)")
        }
        status = hv_native_touch_status()
        ready = status == 2
        if status == 2 { retries = 0 }
        // Device failures retry a bounded number of times: the Mac has to enumerate the
        // USB device inside the helper's window, and an emulated macOS that is busy can
        // miss it once. A timeout is not one of them: the helper was absent or silent,
        // and re-arming on a short delay asks again for as long as it takes — the
        // re-arm agrees in one round trip now that the touchscreen stays attached
        // across an expired session. Permission and version failures are not retried.
        if status == 5, retries < Self.setupRetries {
            retries += 1
            retryAfter = now() + 2
            attempted = false
        }
        if status == 6 {
            retryAfter = now() + 2
            attempted = false
        }
        logStatus(status)
    }

    func stop() {
        hv_native_touch_enable(0)
        ready = false
        attempted = false
        wasActive = false
        retryAfter = nil
    }

    /// The guest's helper is otherwise invisible: a status that never changes looks the
    /// same as a helper that never started, so every change goes to the log with its epoch.
    private func logStatus(_ status: Int32, _ note: String? = nil) {
        guard status != toldStatus || requested != toldRequest else { return }
        toldStatus = status
        toldRequest = requested
        lastFailure = String(cString: hv_native_touch_last_reason())
        // A failure is worth the guest's sentence; being off is not.
        let said = status >= 3 && !lastFailure.isEmpty ? "; the Mac says: \(lastFailure)" : ""
        HengeLog.log("input", "native touch: \(Self.describe(status)) (epoch \(hv_native_touch_epoch())\(note.map { "; \($0)" } ?? "")\(said))")
    }

    private static func describe(_ status: Int32) -> String {
        switch status {
        case 0: return "off"
        case 1: return "waiting for the Mac's helper"
        case 2: return "ready"
        case 3: return "the Mac is older than 27.2"
        case 4: return "Accessibility is not allowed in the Mac"
        case 5: return "the Mac could not connect its touchscreen"
        case 6: return "the Mac's touch helper did not answer"
        default: return "status \(status)"
        }
    }
}
