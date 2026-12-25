import SwiftUI
import UIKit
import UniformTypeIdentifiers
import Darwin

/// What a running Mac shares with this device: the Shared folder in Files, the clipboard, and this device's status.
/// Inside the Mac, the sharing helper (tools/henge-agent.m) mounts the folder, follows the clipboard and supervises
/// the optional native-touch companion (host/share.c).
enum Sharing {
    static var folder: URL {
        FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0].appendingPathComponent("Shared", isDirectory: true)
    }

    static let setUpCommand = "curl -s http://10.0.2.4/.henge/install | sh"
    /// Clears the Apple Account identity cache (`adid`'s ADI data) and restarts the account
    /// processes: what a failed Apple sign-in asks for before trying again.
    static let fixSignInCommand =
        #"sudo sh -c 'rm -rf "/var/root/Library/Application Support/com.apple.adid"/* /Users/Shared/adi/* /var/db/adi/*' && sudo killall -9 adid akd"#
    /// Less background work and drawing in macOS (host/share.c, lighten_script), and back.
    static let lightenCommand = "curl -s http://10.0.2.4/.henge/lighten | sh"
    static let unlightenCommand = "curl -s http://10.0.2.4/.henge/unlighten | sh"

    /// Before a Mac starts.
    static func prepare() {
        try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        // A Unix socket's path can't be long, so the short temporary folder.
        let socket = (NSTemporaryDirectory() as NSString).appendingPathComponent("s.sock")
        henge_vm_share(folder.path, socket, Bundle.main.path(forResource: "henge-agent", ofType: "gz"),
                       Bundle.main.path(forResource: "guest-audio-routing", ofType: "sh"))
    }

    /// The helper asks the server for news at most 25 s apart. The agent's presence moves
    /// slowly, so the answer is cached for a few seconds to keep the 100 ms polling loop
    /// from hammering the helper (and the log) now that it is reliably up.
    private static var helperRunningCached = false
    private static var helperRunningCachedAt: TimeInterval = 0
    static var helperRunning: Bool {
        let now = ProcessInfo.processInfo.systemUptime
        if now - helperRunningCachedAt < 5 {
            return helperRunningCached
        }
        let seen = henge_share_agent_seen()
        helperRunningCached = seen >= 0 && seen < 40
        helperRunningCachedAt = now
        return helperRunningCached
    }

    /// The helper's interface version Henge needs: 1 streams the Mac's Touch Bar, 2 also sends the
    /// lines it logs to Henge, which is the only way a Touch Bar that never appears explains
    /// itself (the device cannot read helper.log on the Mac), 3 starts the Touch Bar server
    /// itself, whose DFR wake is dead on macOS 27 — without it no bar comes from a 27 guest, 4
    /// leaves the DFR simulator alone on macOS 26 and later (where the panel is the display and
    /// the simulator calls can wedge the server for minutes), and 5 asks only the second
    /// generation, woken first, and never the first generation's stream.
    /// A helper from before the header reports none (0), so Guest Tools is installed but out of
    /// date, and running the set up command again updates it (host/share.c).
    static let touchBarHelperVersion: Int32 = 5
    /// The Guest Tools helper's interface version, as its X-Henge-Agent header reports it:
    /// 0 until one reports it (an older helper, or none running).
    static var helperVersion: Int32 { henge_share_agent_version() }

    /// "Send iPad copies to the Mac" (on unless turned off): what is copied on this device goes to the Mac's clipboard as
    /// well, checked whenever Henge is in front, so also on coming back to it. iPadOS asks each time an app reads the
    /// clipboard on its own, unless Paste from Other Apps is set to Allow for Henge.
    static let sendCopiesKey = "henge.clipboard.sendCopies"
    static var sendCopies: Bool { UserDefaults.standard.object(forKey: sendCopiesKey) as? Bool ?? true }

    /// Henge's controls (the floating bar) hidden whenever a helper's menu asks for it; four fingers on the screen
    /// still bring them back.
    static let autoHideKey = "henge.controls.autoHideWithHelper"
    static let controlsRequest = Notification.Name("henge.sharing.controlsRequest") /* userInfo["hidden"]: Bool */
    /// A text field in the Mac took the text, or let it go, as Henge Input reports it
    /// (`/.henge/focus`). The session opens the on-screen keyboard on the first and hides it on the
    /// second; the keyboard button still does both by hand. No report arrives while Henge Input is
    /// not the Mac's input source, and nothing breaks then.
    static let keyboardFocus = Notification.Name("henge.sharing.keyboardFocus") /* userInfo["text"]: Bool */
    @MainActor static var controlsHidden = true /* as the session shows them, for the helper's menu */

    /// The layout the guest's own input source belongs to, as the helper reports it
    /// (`/.henge/keyboard`): what Automatic translates through. Nil until the helper has
    /// reported — and while this Mac runs no helper, so `Keys.layout` keeps its US
    /// fallback. Kept across sessions of the same launch: the Mac's source is the app's
    /// setting, not the session's, and a fresh session reads it before the helper next
    /// reports. The host's stored report (`henge_share_take_keyboard_layout`) is drained
    /// in `bridge()`; this is only its translated form. Read from the typing path, which
    /// is not main-actor isolated, so it is guarded by its own lock: `bridge()` is
    /// main-actor and writes it, `Keys.layout` reads it on any thread.
    private static let guestLayoutLock = NSLock()
    private static var guestLayoutStored: KeyboardLayout?
    @MainActor static var guestKeyboardLayout: KeyboardLayout? {
        get { guestLayoutLock.lock(); defer { guestLayoutLock.unlock() }; return guestLayoutStored }
        set { guestLayoutLock.lock(); guestLayoutStored = newValue; guestLayoutLock.unlock() }
    }

    /// The reported layout, for readers off the main actor (`Keys.layout`, read at every
    /// keypress on whatever thread types).
    static var reportedKeyboardLayout: KeyboardLayout? {
        guestLayoutLock.lock(); defer { guestLayoutLock.unlock() }
        return guestLayoutStored
    }

    @MainActor private static func requestControls(hidden: Bool) {
        NotificationCenter.default.post(name: controlsRequest, object: nil, userInfo: ["hidden": hidden])
    }

    /// While a Mac runs: what is copied on the Mac is copied here too (text, rich text, links, images); with
    /// sendCopiesKey, what is copied here goes to the Mac; this device's status goes to the helper's menu; and a pause
    /// the helper asks for goes where the Home Screen's Pause Mac goes.
    @MainActor static func bridge() async {
        UIDevice.current.isBatteryMonitoringEnabled = true
        var sentChange = UIPasteboard.general.changeCount
        var tick = 0
        var loggedBattery = ""
        var exactBattery: Int?

        var lastCPU = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID), lastTime = DispatchTime.now().uptimeNanoseconds
        var busy = 0.0
        while !Task.isCancelled {
            var count = 0
            if let items = henge_share_take_clipboard_items(&count) {
                let data = Data(bytes: items, count: count)
                free(items)
                let parsed = ClipItems.parse(data)
                if !parsed.isEmpty {
                    UIPasteboard.general.setItems([ClipItems.pasteboardItem(parsed)])
                    sentChange = UIPasteboard.general.changeCount /* ours: not to be sent back */
                }
            }
            let asked = henge_share_take_requests() /* host/share.h HV_SHARE_* */
            if asked & 1 != 0 {
                HengeLog.log("sharing", "the Mac's helper asked to pause")
                NotificationCenter.default.post(name: QuickActions.pauseRequested, object: nil)
            }
            if let source = henge_share_take_keyboard_layout() {
                let reported = String(cString: source)
                free(source)
                if let layout = KeyboardLayout.layout(forSourceID: reported) {
                    if layout != guestKeyboardLayout {
                        HengeLog.log("sharing", "the Mac's input source is \(reported): Automatic follows \(layout.title)")
                        guestKeyboardLayout = layout
                    }
                } else if guestKeyboardLayout != nil {
                    HengeLog.log("sharing", "the Mac's input source is \(reported): no offered layout matches, Automatic stands down to US")
                    guestKeyboardLayout = nil
                }
            }
            let focus = henge_share_take_keyboard_focus()
            if focus >= 0 {
                NotificationCenter.default.post(name: keyboardFocus, object: nil, userInfo: ["text": focus == 1])
            }
            if asked & 2 != 0 { requestControls(hidden: false) }
            if asked & 4 != 0 { requestControls(hidden: true) }
            if asked & 8 != 0 {
                UserDefaults.standard.set(true, forKey: autoHideKey)
                requestControls(hidden: true)
            }
            if asked & 16 != 0 { UserDefaults.standard.set(false, forKey: autoHideKey) }
            let board = UIPasteboard.general
            if board.changeCount != sentChange && sendCopies && UIApplication.shared.applicationState == .active {
                sentChange = board.changeCount /* once per change, even if iPadOS asks and the answer is no */
                let items = ClipItems.from(board)
                if !items.isEmpty { items.withUnsafeBytes { henge_share_set_clipboard_items($0.baseAddress, $0.count) } }
            }
            if tick % 4 == 0 { /* every 2 s */
                let cpu = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID), now = DispatchTime.now().uptimeNanoseconds
                if now > lastTime { busy = Double(cpu &- lastCPU) / Double(now - lastTime) }
                lastCPU = cpu
                lastTime = now
                if tick % 20 == 0 { /* every 10 s: the battery moves slowly */
                    exactBattery = Battery.percent
                    /* Both readings, when either changes: which one this iPad gives, and how often it moves. */
                    let level = UIDevice.current.batteryLevel
                    let exact = exactBattery.map { "\($0)%" } ?? "unavailable"
                    let rounded = level >= 0 ? "\(Int((level * 100).rounded()))%" : "unknown"
                    let battery = "\(exact) exact, \(rounded) from UIDevice"
                    if battery != loggedBattery {
                        HengeLog.log("sharing", "battery: \(battery)")
                        loggedBattery = battery
                    }
                }
                henge_share_set_status(statusJSON(busy: busy, battery: exactBattery))
            }
            tick += 1
            try? await Task.sleep(nanoseconds: 500_000_000)
        }
    }

    /// For a helper's menu: the keys it shows.
    @MainActor static func statusJSON(busy: Double, battery exact: Int?) -> String {
        let device = UIDevice.current
        var status: [String: Any] = [:]
        if let exact { status["battery"] = exact }
        else if device.batteryLevel >= 0 { status["battery"] = Int((device.batteryLevel * 100).rounded()) }
        switch device.batteryState {
        case .charging: status["charging"] = "charging"
        case .full: status["charging"] = "full"
        case .unplugged: status["charging"] = "unplugged"
        default: status["charging"] = "unknown"
        }
        switch ProcessInfo.processInfo.thermalState {
        case .fair: status["thermal"] = "fair"
        case .serious: status["thermal"] = "serious"
        case .critical: status["thermal"] = "critical"
        default: status["thermal"] = "nominal"
        }
        let info = Bundle.main.infoDictionary
        status["henge"] = "\(info?["CFBundleShortVersionString"] as? String ?? "?") (\(info?["CFBundleVersion"] as? String ?? "?"))"
        status["jit"] = henge_vm_state() == 1
        switch henge_vm_cpu_class() {
        case 0: status["cpus"] = "fast"
        case 1: status["cpus"] = "efficiency"
        case 2: status["cpus"] = "pointer"
        default: break
        }
        status["busy"] = (busy * 10).rounded() / 10
        status["controls"] = controlsHidden ? "hidden" : "shown"
        status["autoHide"] = UserDefaults.standard.bool(forKey: autoHideKey)
        guard let data = try? JSONSerialization.data(withJSONObject: status, options: [.sortedKeys]) else { return "{}" }
        return String(decoding: data, as: UTF8.self)
    }

    /// Text from this device, pasted at the Mac's cursor. Without the helper it is typed, as far as the keyboard can.
    static func paste(_ text: String) {
        Task { @MainActor in
            if helperRunning {
                henge_share_set_clipboard(text)
                try? await Task.sleep(nanoseconds: 800_000_000) // for the helper to put it on the Mac's clipboard
                Keys.chord(Keys.command, "v")
            } else {
                await Keys.typeSlowly(text)
            }
        }
    }
}

/// The clipboard as it travels to and from the Mac (host/share.h): items of a type name, a NUL, the length in decimal,
/// a NUL and the bytes. Types: text, rtf, png, url.
enum ClipItems {
    static let maxBytes = 15 * 1024 * 1024 /* the server takes 16 MB */

    static func parse(_ data: Data) -> [String: Data] {
        var out: [String: Data] = [:]
        let bytes = [UInt8](data)
        var at = 0
        while at < bytes.count {
            guard let nul = bytes[at...].firstIndex(of: 0), nul > at,
                  let nul2 = bytes[(nul + 1)...].firstIndex(of: 0),
                  let length = Int(String(decoding: bytes[(nul + 1)..<nul2], as: UTF8.self)),
                  length >= 0, nul2 + 1 + length <= bytes.count else { return [:] }
            out[String(decoding: bytes[at..<nul], as: UTF8.self)] = Data(bytes[(nul2 + 1)..<(nul2 + 1 + length)])
            at = nul2 + 1 + length
        }
        return out
    }

    static func add(_ out: inout Data, _ type: String, _ bytes: Data) {
        out.append(contentsOf: Array(type.utf8) + [0] + Array(String(bytes.count).utf8) + [0])
        out.append(bytes)
    }

    /// One pasteboard item with each representation the Mac sent.
    static func pasteboardItem(_ items: [String: Data]) -> [String: Any] {
        var item: [String: Any] = [:]
        if let text = items["text"].flatMap({ String(data: $0, encoding: .utf8) }) { item[UTType.utf8PlainText.identifier] = text }
        if let rtf = items["rtf"] { item[UTType.rtf.identifier] = rtf }
        if let png = items["png"] { item[UTType.png.identifier] = png }
        if let url = items["url"].flatMap({ String(data: $0, encoding: .utf8) }).flatMap(URL.init(string:)) {
            item[UTType.url.identifier] = url
            if item[UTType.utf8PlainText.identifier] == nil { item[UTType.utf8PlainText.identifier] = url.absoluteString }
        }
        return item
    }

    /// What is on this device's clipboard, as items. Reading it is what iPadOS may ask about.
    static func from(_ board: UIPasteboard) -> Data {
        var out = Data()
        if let text = board.string, !text.isEmpty { add(&out, "text", Data(text.utf8)) }
        if let rtf = board.data(forPasteboardType: UTType.rtf.identifier), out.count + rtf.count < maxBytes { add(&out, "rtf", rtf) }
        if let url = board.url, !url.isFileURL { add(&out, "url", Data(url.absoluteString.utf8)) }
        if board.hasImages {
            let png = board.data(forPasteboardType: UTType.png.identifier) ?? board.image?.pngData()
            if let png, out.count + png.count < maxBytes { add(&out, "png", png) }
        }
        return out
    }
}

/// The battery's charge to the percent, as the status bar shows it. UIDevice.batteryLevel comes in 5% steps (85, 80,
/// ...), so the helper's menu sat at 85% while the iPad said 83% (2026-12-01). IOKit's power source description has
/// the charge itself; it is looked up at run time, and nil (UIDevice then) where it isn't there or says nothing.
enum Battery {
    private typealias CopyInfo = @convention(c) () -> Unmanaged<CFTypeRef>?
    private typealias CopyList = @convention(c) (CFTypeRef) -> Unmanaged<CFArray>?
    private typealias Describe = @convention(c) (CFTypeRef, CFTypeRef) -> Unmanaged<CFDictionary>?

    private static let calls: (CopyInfo, CopyList, Describe)? = {
        guard let kit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY),
              let info = dlsym(kit, "IOPSCopyPowerSourcesInfo"), let list = dlsym(kit, "IOPSCopyPowerSourcesList"),
              let describe = dlsym(kit, "IOPSGetPowerSourceDescription") else { return nil }
        return (unsafeBitCast(info, to: CopyInfo.self), unsafeBitCast(list, to: CopyList.self), unsafeBitCast(describe, to: Describe.self))
    }()

    static var percent: Int? {
        guard let (copyInfo, copyList, describe) = calls, let info = copyInfo()?.takeRetainedValue(),
              let sources = copyList(info)?.takeRetainedValue() as? [CFTypeRef] else { return nil }
        for source in sources {
            guard let found = describe(info, source)?.takeUnretainedValue() as? [String: Any],
                  let current = (found["Current Capacity"] as? NSNumber)?.doubleValue,
                  let maximum = (found["Max Capacity"] as? NSNumber)?.doubleValue, maximum > 0 else { continue }
            return min(100, max(0, Int((current * 100 / maximum).rounded())))
        }
        return nil
    }
}


/// Bridges mDNS / Bonjour (UDP multicast to 224.0.0.251:5353) between the Mac and this device's
/// network. The engine's NAT can't send a multicast, so the engine hands the Mac's mDNS packets
/// here (hv_net_set_mdns_handler) to send on, and every packet the network receives goes back in
/// as a frame (henge_vm_inject_mdns_ipv4). Announcements the Mac sent stay visible to the network
/// without libslirp answering them itself, and AirPlay, printers and Mac-to-Mac discovery work
/// in the guest.
final class MdnsBridge {
    static let shared = MdnsBridge()
    private let queue = DispatchQueue(label: "com.henge.mdns", qos: .utility)
    private var fd: Int32 = -1
    private var readSource: DispatchSourceRead?
    private var recentHashes: [(hash: UInt64, time: UInt64)] = []
    private let hashLock = NSLock()

    private init() {}

    private func fnv1a(_ data: Data) -> UInt64 {
        var h: UInt64 = 14695981039346656037
        for b in data {
            h ^= UInt64(b)
            h &*= 1099511628211
        }
        return h
    }

    /// What we sent in the last 300 ms, by hash: what comes back the same is our own packet
    /// echoed through another interface, not news for the Mac.
    private func rememberOutgoing(_ data: Data) {
        let h = fnv1a(data)
        let now = DispatchTime.now().uptimeNanoseconds
        hashLock.lock()
        recentHashes.append((h, now))
        if recentHashes.count > 32 { recentHashes.removeFirst(recentHashes.count - 32) }
        hashLock.unlock()
    }

    private func isRecentEcho(_ data: Data) -> Bool {
        let h = fnv1a(data)
        let now = DispatchTime.now().uptimeNanoseconds
        hashLock.lock()
        defer { hashLock.unlock() }
        recentHashes.removeAll { now &- $0.time > 300_000_000 }
        return recentHashes.contains { $0.hash == h }
    }

    func start() {
        queue.async {
            if self.fd >= 0 { return }
            let sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)
            guard sock >= 0 else { return }

            var yes: Int32 = 1
            setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, socklen_t(MemoryLayout<Int32>.size))
            setsockopt(sock, SOL_SOCKET, SO_REUSEPORT, &yes, socklen_t(MemoryLayout<Int32>.size))

            var loop: UInt8 = 0
            setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, socklen_t(MemoryLayout<UInt8>.size))

            var addr = sockaddr_in()
            addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
            addr.sin_family = sa_family_t(AF_INET)
            addr.sin_port = UInt16(5353).bigEndian
            addr.sin_addr = in_addr(s_addr: INADDR_ANY.bigEndian)

            let bindRes = withUnsafePointer(to: &addr) {
                $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                    bind(sock, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
                }
            }
            guard bindRes == 0 else {
                close(sock)
                return
            }

            var mreq = ip_mreq(
                imr_multiaddr: in_addr(s_addr: inet_addr("224.0.0.251")),
                imr_interface: in_addr(s_addr: INADDR_ANY.bigEndian)
            )
            setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, socklen_t(MemoryLayout<ip_mreq>.size))

            let flags = fcntl(sock, F_GETFL, 0)
            _ = fcntl(sock, F_SETFL, flags | O_NONBLOCK)

            self.fd = sock
            let src = DispatchSource.makeReadSource(fileDescriptor: sock, queue: self.queue)
            src.setEventHandler {
                MdnsBridge.shared.drainIncoming()
            }
            src.setCancelHandler {
                close(sock)
            }
            self.readSource = src
            src.resume()

            henge_vm_set_mdns_handler { ptr, len in
                guard let ptr = ptr, len > 0 else { return }
                let data = Data(bytes: ptr, count: Int(len))
                MdnsBridge.shared.sendToNetwork(data)
            }
        }
    }

    func stop() {
        henge_vm_set_mdns_handler(nil)
        queue.async {
            self.readSource?.cancel()
            self.readSource = nil
            self.fd = -1
        }
    }

    func sendToNetwork(_ data: Data) {
        rememberOutgoing(data)
        queue.async {
            guard self.fd >= 0 else { return }
            var dst = sockaddr_in()
            dst.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
            dst.sin_family = sa_family_t(AF_INET)
            dst.sin_port = UInt16(5353).bigEndian
            dst.sin_addr = in_addr(s_addr: inet_addr("224.0.0.251"))
            data.withUnsafeBytes { raw in
                guard let base = raw.baseAddress else { return }
                withUnsafePointer(to: &dst) {
                    $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                        _ = sendto(self.fd, base, data.count, 0, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
                    }
                }
            }
        }
    }

    private func drainIncoming() {
        guard fd >= 0 else { return }
        var buf = [UInt8](repeating: 0, count: 1500)
        var srcAddr = sockaddr_in()
        var addrLen = socklen_t(MemoryLayout<sockaddr_in>.size)
        while true {
            let n = withUnsafeMutablePointer(to: &srcAddr) {
                $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                    recvfrom(fd, &buf, buf.count, 0, $0, &addrLen)
                }
            }
            if n <= 0 { break }
            let data = Data(buf[0..<n])
            if isRecentEcho(data) { continue }
            let srcIP = srcAddr.sin_addr.s_addr
            let srcPort = UInt16(bigEndian: srcAddr.sin_port)
            data.withUnsafeBytes { raw in
                guard let base = raw.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return }
                henge_vm_inject_mdns_ipv4(base, UInt32(data.count), srcIP, srcPort)
            }
        }
    }
}