import AppKit
import Foundation
import IOKit

/// Adds the display identity before the touchscreen's event service is created.
/// This observes ordinary USB hardware; it never creates a virtual HID device.
///
/// macOS routes a digitizer to the desktop only when its HID service carries a
/// `displayUUID` from the moment the service is made, and only the service's provider
/// may supply it: setting the property on an existing service does not take. So the UUID
/// is written on the USB HID device as it is published, which is before the event driver
/// matches, and the controller holds its Report Rate feature reply until the write is
/// confirmed, so the driver cannot finish initializing first.
@MainActor
private final class USBDisplayMapper {
    private var port: IONotificationPortRef?
    private var iterator: io_iterator_t = 0
    private var displayUUID = ""
    private var wrote = false

    static func matching(_ serviceClass: String) -> CFDictionary {
        let matching = IOServiceMatching(serviceClass)! as NSMutableDictionary
        matching["IOPropertyMatch"] = ["VendorID": 0x1209, "ProductID": 0xD007]
        return matching as CFDictionary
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
            write(device)
            IOObjectRelease(device)
        }
    }

    private func write(_ device: io_service_t) {
        if IORegistryEntrySetCFProperty(device, "displayUUID" as CFString, displayUUID as CFString) == KERN_SUCCESS {
            wrote = true
        }
    }

    /// Any matching service, not the first one: a device that re-enumerates leaves two
    /// entries for a moment, and the first match is the one macOS is about to drop. Asking
    /// only that one made a write that landed on the live device look like it failed.
    private func any(_ serviceClass: String, _ test: (io_service_t) -> Bool) -> Bool {
        var iterator: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, Self.matching(serviceClass), &iterator) == KERN_SUCCESS else {
            return false
        }
        defer { IOObjectRelease(iterator) }
        var found = false
        while true {
            let service = IOIteratorNext(iterator)
            guard service != 0 else { return found }
            if !found && test(service) { found = true }
            IOObjectRelease(service)
        }
    }

    private func carriesDisplay(_ service: io_service_t) -> Bool {
        // The property sits on the device and is looked for through the service's parents
        // as well as its children, which is where the event service inherits it from.
        let value = IORegistryEntrySearchCFProperty(service, kIOServicePlane, "displayUUID" as CFString, nil,
            IOOptionBits(kIORegistryIterateRecursively | kIORegistryIterateParents))
        return value as? String == displayUUID
    }

    var devicePresent: Bool { any("IOHIDDevice") { _ in true } }

    var mapped: Bool { wrote && any("IOHIDDevice", carriesDisplay) }

    func prepareAttachment() { wrote = false }

    func isAssociated() -> Bool { any("IOHIDEventService", carriesDisplay) }

    func stop() {
        if let port { IONotificationPortDestroy(port) }
        port = nil
        if iterator != 0 { IOObjectRelease(iterator); iterator = 0 }
        wrote = false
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

    // NSScreen.touchCapabilities is macOS 27 and later. Without this annotation the whole
    // companion fails to compile against the macOS 15 deployment target, and the bundle the
    // installer carries is then an older one (or none), which is why it never logged a thing.
    @available(macOS 27.0, *)
    func start(displayID: CGDirectDisplayID) async throws {
        guard #available(macOS 27.2, *),
              let uuid = CGDisplayCreateUUIDFromDisplayID(displayID)?.takeRetainedValue() else {
            throw CocoaError(.featureUnsupported)
        }
        let displayUUID = CFUUIDCreateString(nil, uuid) as String
        try mapper.start(displayUUID: displayUUID)
        do {
            // A prior session can leave a service with a cached display identity.
            // Wait for its actual removal before attaching the replacement. The
            // removal and the new device's enumeration are independent waits: on
            // an emulated Mac the guest's USB stack can take seconds to drop the
            // old device, and one shared deadline let that teardown eat the time
            // the attach needed, so a healthy attach timed out as a whole. Each
            // phase now gets its own window, and its name is in the failure so
            // the companion's log says which half ran out of time.
            try await setConnected(false)
            try await wait(for: "the previous touchscreen to detach") {
                try await state().connected || mapper.devicePresent
            }
            mapper.prepareAttachment()
            try await setConnected(true)
            try await wait(for: "the touchscreen to attach") { !mapper.mapped }
            // The guest's USB stack must have connected the device before the
            // mapping can be acknowledged: the host refuses an acknowledgement
            // for a device it has not yet enumerated.
            try await wait(for: "the guest to connect the touchscreen") {
                !(try await state().connected)
            }
            // The Report Rate feature query holds event-driver initialization
            // until this acknowledgement, closing the publication/cache race.
            try await control(2)
            try await wait(for: "the display to associate the touchscreen") { !mapper.isAssociated() }
            // The desktop also has to discover the newly associated service. This is the
            // last gate and the only one nothing here can arrange: AppKit's capability
            // report is how the desktop says it routed the digitizer to this display. Say
            // what it reported when it never does, so the companion's log tells "not
            // adopted" apart from "adopted, but the screen denies multi-touch".
            do {
                try await wait(for: "the desktop to adopt the touchscreen") {
                    !NSScreen.screens.contains(where: {
                        ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == displayID &&
                            $0.touchCapabilities.contains(.multiTouch)
                    })
                }
            } catch {
                let screens = NSScreen.screens.map { screen -> String in
                    let number = (screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value ?? 0
                    return "\(number):\(screen.touchCapabilities.contains(.multiTouch) ? "multi-touch" : "no multi-touch")"
                }
                NSLog("henge-touch: display \(displayID) was not adopted; screens \(screens.joined(separator: " "))")
                throw error
            }
            active = true
        } catch {
            await stop()
            throw error
        }
    }

    /// Polls until `waiting` is false, with an eight-second window for this phase.
    /// The phase name goes into the timeout error, which the companion logs as
    /// `setup failed:`; that is what tells a slow teardown apart from a slow
    /// enumeration on the next run.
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
