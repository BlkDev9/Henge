import AppKit
import CoreHID
import IOKit.hid


@available(macOS 15, *)
actor NativeTouchDeviceDelegate: HIDVirtualDeviceDelegate {
    enum ReportError: Error { case unsupported }
    func hidVirtualDevice(_ device: HIDVirtualDevice, receivedSetReportRequestOfType type: HIDReportType,
                          id: HIDReportID?, data: Data) async throws { throw ReportError.unsupported }
    func hidVirtualDevice(_ device: HIDVirtualDevice, receivedGetReportRequestOfType type: HIDReportType,
                          id: HIDReportID?, maxSize: Int) async throws -> Data {
        guard type == .feature, id?.rawValue == 2, maxSize >= 1 else { throw ReportError.unsupported }
        let maximum = UInt8(NativeTouchFrame.maximumContacts)
        return maxSize == 1 ? Data([maximum]) : Data([2, maximum])
    }
}

@MainActor
@available(macOS 15, *)
final class SystemNativeTouchDevice: NativeTouchDevice {
    struct Slot {
        var finger: NativeTouchContact
        let hidID: UInt8
        var down = true
        var published = false
        var liftedAt: TimeInterval?
    }
    private var device: HIDVirtualDevice?
    private let usb: USBTouchTransport?
    private var started = false
    private let delegate = NativeTouchDeviceDelegate()
    private var task: Task<Void, Never>?
    private var slots: [Slot?] = Array(repeating: nil, count: NativeTouchFrame.maximumContacts)
    private var pending: [[NativeTouchContact]] = []
    private var hadReport = false
    private var lastSentReport: Data?
    private var lastDownIDs = Set<UInt8>()
    private var transitionDeadline: TimeInterval = 0
    private func allowed(_ contacts: [NativeTouchContact]) -> Bool {
        contacts.allSatisfy(\.isValid) && (usb != nil || AXIsProcessTrusted())
    }
    var onFailure: ((String) -> Void)?
    /// What the USB transport found once it was ready, for helper.log ("the screen reports
    /// no touch; HengeTouch1 (Transport=USB, ...)"). Empty on the virtual-device path.
    private(set) var note = ""

    init(usb: USBTouchTransport? = nil) { self.usb = usb }

    func start(displayID: CGDirectDisplayID) async throws {
        if let usb {
            try await usb.start(displayID: displayID)
            started = true
            note = usb.note
            try await dispatch(report())
            return
        }
        guard let uuid = CGDisplayCreateUUIDFromDisplayID(displayID)?.takeRetainedValue() else { throw CocoaError(.featureUnsupported) }
        let displayUUID = CFUUIDCreateString(nil, uuid) as String
        let access = IOHIDCheckAccess(kIOHIDRequestTypePostEvent)
        if access.rawValue != 0 {
            /* The Accessibility prompt is only raised when the helper asks to post input:
               checking AXIsProcessTrusted() without asking left the pane empty and the
               requirement invisible. Ask now, and say so -- the session picks the device
               up once the permission is granted. */
            // The key is kAXTrustedCheckOptionPrompt; its value is a compile-time
            // string, taken directly to keep the CFString global out of strict
            // concurrency's shared-mutable-state check.
            let options = ["AXTrustedCheckOptionPrompt": true] as [String: Any]
            AXIsProcessTrustedWithOptions(options as CFDictionary)
            throw NSError(domain: NSCocoaErrorDomain, code: CocoaError.userCancelled.rawValue,
                userInfo: [NSLocalizedDescriptionKey:
                    "Accessibility is required to post touch input (IOHIDCheckAccess returned \(access.rawValue))"])
        }
        guard let device = HIDVirtualDevice(properties: .init(descriptor: NativeTouchDescriptor.descriptor(),
            vendorID: 0x1209, productID: 0xD006, transport: .virtual,
            product: "Henge touchscreen", manufacturer: "Henge",
            uniqueID: UUID().uuidString,
            extraProperties: [kIOHIDDisplayIntegratedKey: NSNumber(value: true), "displayUUID": displayUUID as NSString])) else {
            throw CocoaError(.featureUnsupported)
        }
        self.device = device /* taken before activate: a refused activation is still the caller's to stop */
        await device.activate(delegate: delegate)
        started = true
        // Validate report dispatch before advertising readiness to the host.
        try await device.dispatchInputReport(data: report(), timestamp: .now)
    }

    func enqueue(_ contacts: [NativeTouchContact]) {
        guard contacts.count <= NativeTouchFrame.maximumContacts else { releaseAll(); return }
        // Neutral heartbeats do not need a report loop once every finger has lifted.
        if contacts.isEmpty && pending.isEmpty && slots.allSatisfy({ $0 == nil }) { return }
        if let last = pending.last, Set(last.map(\.id)) == Set(contacts.map(\.id)) {
            pending[pending.count-1] = contacts
        } else { pending.append(contacts) }
        if pending.count > 64 { releaseAll(); onFailure?("Input queue overflow; lift all fingers.") }
        guard task == nil else { return }
        task = Task { [weak self] in
            guard let self else { return }
            defer { self.task = nil }
            while !Task.isCancelled {
                do {
                    try await self.tick()
                    // Finish the lift/slot-retirement sequence before sleeping until new input.
                    if self.pending.isEmpty && !self.hadReport && self.slots.allSatisfy({ $0 == nil }) { return }
                    try await Task.sleep(for: .milliseconds(16))
                }
                catch is CancellationError { return }
                catch { self.releaseAll(); self.onFailure?(error.localizedDescription); return }
            }
        }
    }

    func releaseAll() {
        pending.removeAll()
        for index in slots.indices {
            guard var slot = slots[index] else { continue }
            if !slot.published { slots[index] = nil; continue }
            if slot.down { slot.down = false; slot.liftedAt = nil; slots[index] = slot }
        }
    }

    func stop() async {
        task?.cancel(); await task?.value; task = nil
        let remaining = transitionDeadline-ProcessInfo.processInfo.systemUptime
        if remaining > 0 { try? await Task.sleep(for: .seconds(remaining)) }
        releaseAll()
        if started {
            let lifted = report()
            if lifted != lastSentReport { try? await dispatch(lifted) }
            try? await Task.sleep(for: .milliseconds(70))
            slots = Array(repeating: nil, count: NativeTouchFrame.maximumContacts)
            try? await dispatch(report())
        }
        await usb?.stop()
        started = false
        device = nil; hadReport = false
    }

    private func dispatch(_ report: Data) async throws {
        if let usb { try await usb.send(report) }
        else if let device { try await device.dispatchInputReport(data: report, timestamp: .now) }
        else { throw CocoaError(.featureUnsupported) }
    }

    private func tick() async throws {
        guard started else { return }
        let now = ProcessInfo.processInfo.systemUptime
        // AppKit needs time to consume each contact transition's change mask.
        guard now >= transitionDeadline else { return }
        for index in slots.indices {
            if let slot = slots[index], !slot.down, let lifted = slot.liftedAt, now-lifted >= 0.06 { slots[index] = nil }
        }
        if let desired = pending.first {
            if !allowed(desired) { releaseAll() }
            else {
                let new = desired.filter { finger in !slots.contains { $0?.finger.id == finger.id } }
                if new.count <= slots.filter({ $0 == nil }).count {
                    pending.removeFirst()
                    for index in slots.indices {
                        guard var slot = slots[index] else { continue }
                        if let finger = desired.first(where: { $0.id == slot.finger.id }), slot.down {
                            slot.finger = finger
                        } else if slot.down { slot.down = false; slot.liftedAt = nil }
                        slots[index] = slot
                    }
                    for finger in new {
                        if let free = slots.firstIndex(where: { $0 == nil }) {
                            slots[free] = Slot(finger: finger, hidID: UInt8(free + 1))
                        }
                    }
                }
            }
        }
        let down = slots.compactMap { $0 }.filter(\.down).map(\.finger)
        if !down.isEmpty && !allowed(down) { releaseAll() }
        let occupied = slots.contains { $0 != nil }
        if occupied || hadReport {
            let data = report()
            guard data != lastSentReport else { return }
            let downIDs = Set(slots.compactMap { $0 }.filter(\.down).map { $0.finger.id })
            for index in slots.indices where slots[index]?.down == true { slots[index]?.published = true }
            for index in slots.indices where slots[index]?.down == false && slots[index]?.liftedAt == nil { slots[index]?.liftedAt = now }
            try await dispatch(data)
            if downIDs != lastDownIDs { transitionDeadline = ProcessInfo.processInfo.systemUptime + 0.06 }
            lastDownIDs = downIDs; lastSentReport = data
            hadReport = occupied
        }
    }

    private func report() -> Data {
        var bytes: [UInt8] = [1]
        // Pack valid contacts first; gaps trigger AppKit's "Missing Touches" assertion.
        let occupied = slots.compactMap { $0 }
        for index in 0..<NativeTouchFrame.maximumContacts {
            if index < occupied.count {
                let slot = occupied[index]
                let x = UInt16((min(1,max(0,slot.finger.x))*32767).rounded())
                let y = UInt16((min(1,max(0,slot.finger.y))*32767).rounded())
                bytes += [slot.down ? 3 : 2, slot.hidID, UInt8(x&255), UInt8(x>>8), UInt8(y&255), UInt8(y>>8)]
            } else { bytes += Array(repeating: 0, count: 6) }
        }
        bytes.append(UInt8(occupied.count))
        return Data(bytes)
    }
}
