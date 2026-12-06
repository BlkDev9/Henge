import Foundation
import Observation

/// Negotiates the optional guest companion. Trackpad remains the default and fallback.
@MainActor @Observable
final class NativeTouchSession {
    var requested = false {
        didSet { defaults.set(requested, forKey: Self.preferenceKey) }
    }
    private(set) var ready = false
    private(set) var status: Int32 = 0
    /// The guest helper's own words about the last failure: which of its setup phases
    /// gave up is the one thing a status number cannot say.
    private(set) var lastFailure = ""
    private static let preferenceKey = "nativeTouchRequested"
    /// A setup that runs out of time is tried again this many times: the Mac has to
    /// enumerate the USB device inside the helper's window, and an emulated macOS
    /// that is busy can miss it once. Permission and version failures are not retried.
    private static let setupRetries = 3
    /// A session that has stayed ready this long is working, and earns a fresh retry
    /// budget. One that reaches ready for a moment and then drops has not recovered:
    /// its attempts stay counted, or a device that attaches and immediately fails
    /// would restart the whole negotiation for ever.
    private static let steadyReady: TimeInterval = 10
    private let defaults: UserDefaults
    private let now: () -> TimeInterval
    private var attempted = false
    private var wasActive = false
    private var retryAfter: TimeInterval?
    private var retries = 0
    private var steadySince: TimeInterval?
    /// What the log has already been told, so a status that does not change is said once.
    private var toldStatus: Int32 = -1
    private var toldRequest: Bool?

    init(defaults: UserDefaults = .standard,
         now: @escaping () -> TimeInterval = { ProcessInfo.processInfo.systemUptime }) {
        self.defaults = defaults
        self.now = now
        requested = defaults.bool(forKey: Self.preferenceKey)
        // The companion travels in the app bundle, and the helper update command installs it
        // from there. Without it the Mac's helper has nothing to launch, and nothing else says so.
        let package = Bundle.main.path(forResource: "henge-touch-agent.tar", ofType: "gz")
        HengeLog.log("input", "native touch: requested \(requested), helper package \(package == nil ? "missing" : "present")")
    }

    func changedRequest() {
        stop()
        status = 0
        retries = 0
        steadySince = nil
        HengeLog.log("input", "native touch: \(requested ? "on" : "off")")
    }

    func poll(active: Bool, helperRunning: Bool) {
        let wantsInput = requested && active
        if !wantsInput {
            if wasActive { stop() }
            wasActive = false
            return
        }
        wasActive = true
        // Booting the guest can take much longer than the negotiation timeout.
        guard helperRunning else {
            // Only before the first ask: the agent pings at most every 25 s and
            // helperRunning is a 40 s window, so a lapse on a loaded guest is
            // normal. Stopping here used to unplug the USB touchscreen and spend
            // a setup retry on that churn — the device then churned epochs and a
            // disconnect mid-flight was refused (status 6), which is what made
            // native touch come and go. A companion that really stalled is the
            // USB device's own watchdog's business.
            if !attempted {
                status = 1
                logStatus(status, "the Mac's sharing helper is not connected")
            }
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
            HengeLog.log("input", "native touch: asked the Mac's helper, epoch \(epoch)")
        }
        status = hv_native_touch_status()
        ready = status == 2
        if status == 2 {
            if steadySince == nil { steadySince = now() }
            if now() - (steadySince ?? 0) >= Self.steadyReady { retries = 0 }
        } else {
            steadySince = nil
        }
        // Only timeouts and failed setups are transient. Permission and device errors
        // remain visible until the user changes the setup or reconnects. Both
        // transient kinds are retried a bounded number of times: every retry enables
        // a new epoch, which unplugs and replugs the guest's USB touchscreen, so an
        // unbounded retry here disconnects it over and over.
        if status == 6, retries < Self.setupRetries {
            retries += 1
            retryAfter = now() + 2
        }
        if status == 5, retries < Self.setupRetries {
            retries += 1
            retryAfter = now() + 3
        }
        lastFailure = String(cString: hv_native_touch_last_reason())
        logStatus(status)
    }

    func stop() {
        hv_native_touch_enable(0)
        ready = false
        attempted = false
        wasActive = false
        retryAfter = nil
        steadySince = nil
    }

    /// The guest's helper is otherwise invisible: a status that never changes looks the
    /// same as a helper that never started, so every change goes to the log with its epoch.
    private func logStatus(_ status: Int32, _ note: String? = nil) {
        guard status != toldStatus || requested != toldRequest else { return }
        toldStatus = status
        toldRequest = requested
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
