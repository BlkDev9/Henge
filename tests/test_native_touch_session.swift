import Foundation

@main enum NativeTouchSessionTests {
    @MainActor static func main() {
        let suite = "NativeTouchSessionTests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }
        var time: TimeInterval = 0
        let session = NativeTouchSession(defaults: defaults, now: { time })
        session.poll(active: true, helperRunning: true)
        precondition(!session.ready && hv_native_touch_status() == 0)
        session.requested = true
        precondition(NativeTouchSession(defaults: defaults).requested, "The choice must survive a new session")
        session.changedRequest()
        session.poll(active: true, helperRunning: false)
        precondition(session.status == 1 && hv_native_touch_status() == 1,
                     "Ask even when the sharing helper has not been heard from")
        session.poll(active: true, helperRunning: true)
        precondition(session.status == 1 && !session.ready)
        let first = hv_native_touch_epoch()
        // Losing the active surface mid-setup (the panel opens to look at the status) must not
        // move the epoch: the companion's connect, mapping and READY all carry it.
        session.poll(active: false, helperRunning: true)
        precondition(hv_native_touch_status() == 1 && hv_native_touch_epoch() == first,
                     "Opening a panel during setup must not throw the setup away")
        session.poll(active: true, helperRunning: true)
        precondition(hv_native_touch_epoch() == first && session.status == 1)
        hv_native_touch_report(first, 2)
        session.poll(active: true, helperRunning: true)
        precondition(session.ready)
        session.poll(active: false, helperRunning: true)
        precondition(!session.ready && hv_native_touch_status() == 0)
        session.poll(active: true, helperRunning: true)
        precondition(hv_native_touch_epoch() != first)
        hv_native_touch_report(hv_native_touch_epoch(), 4)
        session.poll(active: true, helperRunning: true)
        precondition(!session.ready && session.status == 4)
        let failed = hv_native_touch_epoch()
        time = 100
        session.poll(active: true, helperRunning: true)
        precondition(hv_native_touch_epoch() == failed, "Failures must not cause a retry loop")
        session.requested = false
        precondition(!NativeTouchSession(defaults: defaults).requested, "Disabling native touch must also persist")
        session.changedRequest()
        session.poll(active: true, helperRunning: true)
        precondition(!session.ready && session.status == 0)
        session.requested = true
        session.changedRequest()
        session.poll(active: true, helperRunning: true)
        hv_native_touch_report(hv_native_touch_epoch(), 2)
        session.poll(active: true, helperRunning: true)
        precondition(session.ready)

        // Exercise the real transport watchdog; advance only the reconnect delay.
        Thread.sleep(forTimeInterval: 0.8)
        session.poll(active: true, helperRunning: true)
        precondition(!session.ready && session.status == 6)
        let timedOut = hv_native_touch_epoch()
        time += 1.9
        session.poll(active: true, helperRunning: true)
        precondition(session.status == 6 && hv_native_touch_epoch() == timedOut, "Retries need a backoff")
        time += 0.2
        session.poll(active: true, helperRunning: true)
        precondition(session.status == 1 && hv_native_touch_epoch() != timedOut, "A timeout must reconnect without toggling")
        hv_native_touch_report(hv_native_touch_epoch(), 2)
        session.poll(active: true, helperRunning: true)
        precondition(session.ready)

        // Staying ready earns a fresh budget; reaching ready for a moment does not.
        time += 11
        session.poll(active: true, helperRunning: true)
        precondition(session.ready)

        // A touchscreen that comes up and immediately fails again must not restart
        // the whole negotiation for ever: each attempt unplugs and replugs it. The
        // budget is per activation, and a ready that does not last keeps it spent.
        var reconnects = 0
        for _ in 0..<6 {
            hv_native_touch_report(hv_native_touch_epoch(), 5)
            session.poll(active: true, helperRunning: true)
            precondition(!session.ready && session.status == 5)
            time += 3
            session.poll(active: true, helperRunning: true)
            guard session.status == 1 else { break }  // no retry left: the state stays put
            reconnects += 1
            hv_native_touch_report(hv_native_touch_epoch(), 2)
            session.poll(active: true, helperRunning: true)
            precondition(session.ready)
        }
        precondition(reconnects == 3, "Three attempts per activation, then it gives up")
        let exhausted = hv_native_touch_epoch()
        time += 60
        for _ in 0..<3 { session.poll(active: true, helperRunning: true) }
        precondition(session.status == 5 && hv_native_touch_epoch() == exhausted,
                     "Spent attempts must not start a new negotiation")
        // Losing the helper's pings alone neither releases nor renegotiates: the companion
        // dials Henge itself, so stale pings say nothing about it (649af84). The exhausted
        // budget stays put until stop() releases the session.
        session.poll(active: true, helperRunning: false)
        precondition(!session.ready && session.status == 5 && hv_native_touch_epoch() == exhausted,
                     "Stale helper pings must not release or renegotiate the session")
        session.stop()
        precondition(!session.ready && hv_native_touch_status() == 0)
        precondition(NativeTouchSession(defaults: defaults).requested, "Stopping must preserve the choice")
        print("native touch session: persistence, delayed helper, suspend, fallback and automatic retry passed")
    }
}
