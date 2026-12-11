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
            let written = IORegistryEntrySetCFProperty(device, "displayUUID" as CFString, displayUUID as CFString)
            if written == KERN_SUCCESS {
                // The display's identity alone associates the digitizer; making the screen
                // touchable also needs the digitizer to say it belongs to the machine, the
                // way a built-in touchscreen's does. Without it the event service reaches
                // the desktop with no touch to give, and the screen reports multiTouch as
                // absent for ever ("screen 1: no touch"). The CoreHID provider sets this
                // key when it creates its device; here it is written on the USB device as
                // it publishes, before the event driver matches, so its event service
                // inherits it the same way it inherits displayUUID.
                let integrated = IORegistryEntrySetCFProperty(device, kIOHIDDisplayIntegratedKey as CFString,
                                                              NSNumber(value: true))
                if integrated == KERN_SUCCESS { IORegistryEntryGetRegistryEntryID(device, &mappedRegistryID) }
            }
            IOObjectRelease(device)
        }
    }

    var devicePresent: Bool {
        var present = false
        forEachMatching("IOHIDDevice") { _ in present = true }
        return present
    }

    var mapped: Bool {
        guard mappedRegistryID != 0 else { return false }
        var found = false
        forEachMatching("IOHIDDevice") { device in
            guard !found else { return }
            let value = IORegistryEntrySearchCFProperty(device, kIOServicePlane, "displayUUID" as CFString, nil, 0)
            found = value as? String == displayUUID
        }
        return found
    }

    func prepareAttachment() { mappedRegistryID = 0 }

    func isAssociated() -> Bool {
        var associated = false
        forEachMatching("IOHIDEventService") { service in
            guard !associated else { return }
            let value = IORegistryEntrySearchCFProperty(service, kIOServicePlane, "displayUUID" as CFString, nil,
                IOOptionBits(kIORegistryIterateRecursively | kIORegistryIterateParents))
            associated = value as? String == displayUUID
        }
        return associated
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
            // A prior session can leave a service with a cached display identity.
            // Wait for its actual removal before attaching the replacement. Each of
            // the four phases gets its own window: on an emulated Mac the guest's USB
            // stack can take seconds for a single phase, and one shared deadline let
            // the teardown eat the time the attach needed, so a healthy attach timed
            // out as a whole. The phase's name is in the timeout error, which the
            // companion logs as `setup failed:` -- that is what tells a slow teardown
            // apart from a slow enumeration on the next run, and a plain
            // NSURLErrorTimedOut otherwise says "(null)".
            try await setConnected(false)
            try await wait(for: "the previous touchscreen to detach") {
                try await state().connected || mapper.devicePresent
            }
            mapper.prepareAttachment()
            try await setConnected(true)
            try await wait(for: "the touchscreen to attach") { !mapper.mapped }
            // The Report Rate feature query holds event-driver initialization
            // until this acknowledgement, closing the publication/cache race.
            try await control(2)
            try await wait(for: "the display to associate the touchscreen") { !mapper.isAssociated() }
            // The desktop also has to discover the newly associated service. A timeout here
            // is macOS's own decision, so the screens it was choosing between go into the
            // error: "adopted, but the screen says it cannot be touched" is a different
            // answer from "the desktop has not adopted it at all".
            do {
                try await wait(for: "the desktop to adopt the touchscreen") {
                    !NSScreen.screens.contains(where: {
                        ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == displayID &&
                            $0.touchCapabilities.contains(.multiTouch)
                    })
                }
            } catch {
                let failure = error as NSError
                let screens = NSScreen.screens.map { screen -> String in
                    let identifier = (screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value ?? 0
                    return "screen \(identifier): \(screen.touchCapabilities.contains(.multiTouch) ? "multi-touch" : "no touch")"
                }
                throw NSError(domain: failure.domain, code: failure.code, userInfo: [
                    NSLocalizedDescriptionKey: "\(failure.localizedDescription) (\(screens.isEmpty ? "no screens" : screens.joined(separator: ", ")))",
                ])
            }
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
