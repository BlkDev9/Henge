import AppKit
import Foundation
import IOKit
import IOKit.hid

/// Adds the display identity before the touchscreen's event service is matched.
/// This observes ordinary USB hardware; it never creates a virtual HID device.
@MainActor
private final class USBDisplayMapper {
    private var port: IONotificationPortRef?
    private var iterator: io_iterator_t = 0
    private var displayUUID = ""
    private var mappedRegistryID: UInt64 = 0
    /* The services in the registry before the attach, so the attach waits can
       tell the new device's entries from the previous session's: macOS keeps a
       removed device's registry entries for seconds after the controller has
       already dropped it, and waiting for that cleanup delayed every reconnect
       by however long macOS took, while trusting the stale entries would have
       ended the attach waits before the new device was up at all. */
    private var priorDevices: Set<UInt64> = []
    private var priorServices: Set<UInt64> = []

    static func matching(_ serviceClass: String) -> CFDictionary {
        let matching = IOServiceMatching(serviceClass)! as NSMutableDictionary
        matching["IOPropertyMatch"] = ["VendorID": 0x1209, "ProductID": 0xD007]
        return matching as CFDictionary
    }

    /// Visits every matching service. A device that re-enumerates briefly leaves two:
    /// reading only the first can judge the live device's identity missing while the
    /// entry macOS was about to drop answered the query.
    private func forEachMatching(_ serviceClass: String, _ body: (io_registry_entry_t) -> Void) {
        var iterator: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, Self.matching(serviceClass), &iterator) == KERN_SUCCESS else { return }
        defer { IOObjectRelease(iterator) }
        while true {
            let device = IOIteratorNext(iterator)
            guard device != 0 else { return }
            body(device)
            IOObjectRelease(device)
        }
    }

    func start(displayUUID: String) throws {
        self.displayUUID = displayUUID
        guard let port = IONotificationPortCreate(kIOMainPortDefault),
              let source = IONotificationPortGetRunLoopSource(port)?.takeUnretainedValue() else {
            throw CocoaError(.featureUnsupported)
        }
        self.port = port
        CFRunLoopAddSource(CFRunLoopGetMain(), source, .defaultMode)
        let result = IOServiceAddMatchingNotification(port, kIOPublishNotification,
            Self.matching("IOHIDDevice"), { context, iterator in
                guard let context else { return }
                MainActor.assumeIsolated {
                    Unmanaged<USBDisplayMapper>.fromOpaque(context).takeUnretainedValue().bind(iterator)
                }
            }, Unmanaged.passUnretained(self).toOpaque(), &iterator)
        guard result == KERN_SUCCESS else {
            stop()
            throw NSError(domain: NSOSStatusErrorDomain, code: Int(result))
        }
        bind(iterator)
    }

    private func bind(_ iterator: io_iterator_t) {
        while true {
            let device = IOIteratorNext(iterator)
            guard device != 0 else { return }
            /* Only the display's identity. `DisplayIntegrated` was tried here and is left off
               on purpose: the desktop refused to touch the screen with it present, with it
               absent, on a built-in display either way, while the registry showed it as Yes on
               the event service -- an integrated flag on a USB transport is not a combination
               the desktop's adoption accepts. The configuration upstream's validation passed
               carries only displayUUID, on a display that reports itself external. */
            if IORegistryEntrySetCFProperty(device, "displayUUID" as CFString, displayUUID as CFString) == KERN_SUCCESS {
                IORegistryEntryGetRegistryEntryID(device, &mappedRegistryID)
            }
            IOObjectRelease(device)
        }
    }

    var mapped: Bool {
        guard mappedRegistryID != 0 else { return false }
        var found = false
        forEachMatching("IOHIDDevice") { device in
            guard !found else { return }
            var id: UInt64 = 0
            IORegistryEntryGetRegistryEntryID(device, &id)
            guard !priorDevices.contains(id) else { return }
            let value = IORegistryEntrySearchCFProperty(device, kIOServicePlane, "displayUUID" as CFString, nil, 0)
            found = value as? String == displayUUID
        }
        return found
    }

    private func collectIDs(_ serviceClass: String) -> Set<UInt64> {
        var ids: Set<UInt64> = []
        forEachMatching(serviceClass) { device in
            var id: UInt64 = 0
            IORegistryEntryGetRegistryEntryID(device, &id)
            ids.insert(id)
        }
        return ids
    }

    func prepareAttachment() {
        mappedRegistryID = 0
        priorDevices = collectIDs("IOHIDDevice")
        priorServices = collectIDs("IOHIDEventService")
    }

    func isAssociated() -> Bool {
        var associated = false
        forEachMatching("IOHIDEventService") { service in
            guard !associated else { return }
            var id: UInt64 = 0
            IORegistryEntryGetRegistryEntryID(service, &id)
            guard !priorServices.contains(id) else { return }
            let value = IORegistryEntrySearchCFProperty(service, kIOServicePlane, "displayUUID" as CFString, nil,
                IOOptionBits(kIORegistryIterateRecursively | kIORegistryIterateParents))
            associated = value as? String == displayUUID
        }
        return associated
    }

    /// What the guest's HID stack made of the digitizer, in one line for helper.log: the
    /// event service the driver created for it, and the properties macOS set on that
    /// service. A service here is the driver's acceptance; the properties say how the
    /// desktop classed the device (a transport of "USB" with Built-In off is a screen's
    /// digitizer on a cable, not a panel's).
    var serviceDescription: String {
        var said = "no event service"
        forEachMatching("IOHIDEventService") { service in
            guard said == "no event service" else { return }
            var name = [CChar](repeating: 0, count: 128)
            guard IORegistryEntryGetName(service, &name) == KERN_SUCCESS else { return }
            var parts: [String] = []
            for key in [kIOHIDTransportKey, kIOHIDBuiltInKey, "DisplayIntegrated"] {
                guard let value = IORegistryEntryCreateCFProperty(service, key as CFString, nil, 0)?.takeRetainedValue()
                else { continue }
                parts.append("\(key)=\(value)")
            }
            let text = name.withUnsafeBufferPointer { buffer in
                String(decoding: buffer.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }, as: UTF8.self)
            }
            said = text + (parts.isEmpty ? "" : " (\(parts.joined(separator: ", ")))")
        }
        return said
    }

    func stop() {
        if let port { IONotificationPortDestroy(port) }
        port = nil
        if iterator != 0 { IOObjectRelease(iterator); iterator = 0 }
        mappedRegistryID = 0
    }
}

@MainActor
final class USBTouchTransport {
    private struct State: Decodable {
        let version: Int
        let epoch: UInt32
        let available: Bool
        let connected: Bool
    }
    private let connection: GuestConnection
    private let epoch: UInt32
    private let mapper = USBDisplayMapper()
    private let base = URL(string: "http://10.0.2.4/.henge/native-touch-usb")!
    private(set) var active = false
    /// What the setup found, for helper.log: the screen's own touch answer (recorded, not
    /// believed) and the event service the guest's driver made for the digitizer.
    private(set) var note = ""

    init(connection: GuestConnection, epoch: UInt32) { self.connection = connection; self.epoch = epoch }

    private func setConnected(_ connected: Bool) async throws {
        try await control(connected ? 1 : 0)
    }

    private func control(_ action: Int) async throws {
        var request = URLRequest(url: base)
        request.httpMethod = "PUT"
        request.httpBody = Data("\(epoch) \(action)".utf8)
        let (_, response) = try await connection.data(for: request)
        guard (response as? HTTPURLResponse)?.statusCode == 204 else { throw URLError(.badServerResponse) }
    }

    private func state() async throws -> State {
        let (data, response) = try await connection.data(from: base)
        guard (response as? HTTPURLResponse)?.statusCode == 200 else { throw URLError(.badServerResponse) }
        let state = try JSONDecoder().decode(State.self, from: data)
        guard state.version == 1, state.epoch == epoch, state.available else { throw URLError(.badServerResponse) }
        return state
    }

    func start(displayID: CGDirectDisplayID) async throws {
        guard #available(macOS 27.2, *),
              let uuid = CGDisplayCreateUUIDFromDisplayID(displayID)?.takeRetainedValue() else {
            throw CocoaError(.featureUnsupported)
        }
        let displayUUID = CFUUIDCreateString(nil, uuid) as String
        try mapper.start(displayUUID: displayUUID)
        do {
            // The device is often still attached from the last session: the host keeps
            // it across an expired session so a re-arm need not replug it. A replug is
            // the seconds-long enumeration that hung the pointer; with the device
            // attached, its display association is macOS's own and is still on it, so
            // both waits of a fresh attach answer at once and the setup is one round
            // trip. A fresh attach runs the three windows it always did.
            if try await state().connected {
                try await control(2)
            } else {
            // Detach at the host, then attach again. Each of the three phases gets
            // its own window: on an emulated Mac the guest's USB stack can take
            // seconds for a single phase, and one shared deadline let the teardown
            // eat the time the attach needed, so a healthy attach timed out as a
            // whole. The phase's name is in the timeout error, which the companion
            // logs as `setup failed:` -- that is what tells a slow teardown apart
            // from a slow enumeration on the next run, and a plain
            // NSURLErrorTimedOut otherwise says "(null)".
            // The detach wait is the controller's state, not macOS's registry:
            // waiting there for the old device's entries to vanish cost macOS's
            // own cleanup time -- seconds after the controller had already
            // dropped the device -- and made every reconnect start late. The
            // attach waits below compare against the snapshot prepareAttachment
            // takes, so the stale entries cannot satisfy them either.
            try await setConnected(false)
            try await wait(for: "the previous touchscreen to detach") {
                try await state().connected
            }
            mapper.prepareAttachment()
            try await setConnected(true)
            try await wait(for: "the touchscreen to attach") { !mapper.mapped }
            // The Report Rate feature query holds event-driver initialization
            // until this acknowledgement, closing the publication/cache race.
            try await control(2)
            }
            try await wait(for: "the display to associate the touchscreen") { !mapper.isAssociated() }
            /* The setup ends here, because everything after it is the desktop's and is not
               observable from here. macOS 27's NSScreen.touchCapabilities is not a per-screen
               answer: Apple's TN3212 says it "returns true for all displays when a touch-capable
               Sidecar display is connected" and tells apps to handle events regardless of input
               source rather than to check it. Waited on as a phase, it timed out a screen the
               guest had already adopted, and reported it as "no touch" -- the state this setting
               was stuck in. It is recorded here, and the digitizer's own reports are the test. */
            note = "the screen reports \(Self.screenSaysTouch(displayID) ? "multi-touch" : "no touch"); "
                + mapper.serviceDescription
            active = true
        } catch {
            await stop()
            throw error
        }
    }

    /// Polls until `waiting` is false, with a twenty-second window for this phase.
    private func wait(for phase: String, _ waiting: () async throws -> Bool) async throws {
        let deadline = ProcessInfo.processInfo.systemUptime + 20
        while try await waiting() {
            guard ProcessInfo.processInfo.systemUptime < deadline else {
                throw NSError(domain: NSURLErrorDomain, code: URLError.timedOut.rawValue,
                              userInfo: [NSLocalizedDescriptionKey: "timed out waiting for \(phase)"])
            }
            try await Task.sleep(for: .milliseconds(25))
        }
    }

    /// macOS 27's own answer about one screen. Read once, for the log: see the note in
    /// `start` about why it is not a gate. A guest older than 27 has no such API at all.
    private static func screenSaysTouch(_ displayID: CGDirectDisplayID) -> Bool {
        if #available(macOS 27.0, *) {
            return NSScreen.screens.contains {
                ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == displayID
                    && $0.touchCapabilities.contains(.multiTouch)
            }
        }
        return false
    }

    func send(_ report: Data) async throws {
        guard active, report.count == 32 else { throw CocoaError(.featureUnsupported) }
        var generation = epoch.littleEndian
        var body = withUnsafeBytes(of: &generation) { Data($0) }
        body.append(report)
        var request = URLRequest(url: base.appendingPathComponent("report"))
        request.httpMethod = "PUT"
        request.httpBody = body
        let (_, response) = try await connection.data(for: request)
        guard (response as? HTTPURLResponse)?.statusCode == 204 else { throw URLError(.badServerResponse) }
    }

    func stop() async {
        active = false
        try? await setConnected(false)
        mapper.stop()
    }
}
