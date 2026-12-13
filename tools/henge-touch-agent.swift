import AppKit
import Foundation
import Darwin

/* The companion is started by the sharing helper, so NSLog alone can leave no trace a
   person can read. The same directory the helper writes helper.log in is used here, and
   each line is flushed before the next. */
private let helperLogPath = (NSHomeDirectory() as NSString)
    .appendingPathComponent("Library/Application Support/Henge/helper.log")

private func helperLog(_ message: String) {
    let clock = DateFormatter()
    clock.dateFormat = "HH:mm:ss"
    let data = Data("\(clock.string(from: Date())) touch: \(message)\n".utf8)
    let files = FileManager.default
    let folder = (helperLogPath as NSString).deletingLastPathComponent
    try? files.createDirectory(atPath: folder, withIntermediateDirectories: true)
    if let size = (try? files.attributesOfItem(atPath: helperLogPath))?[.size] as? NSNumber,
       size.intValue > 256 * 1024 {
        try? files.removeItem(atPath: helperLogPath)
    }
    if !files.fileExists(atPath: helperLogPath) { files.createFile(atPath: helperLogPath, contents: nil) }
    if let file = FileHandle(forWritingAtPath: helperLogPath) {
        _ = try? file.seekToEnd()
        _ = try? file.write(contentsOf: data)
        _ = try? file.close()
    }
    NSLog("Henge touch: %@", message)
}

private func diagnostic(_ message: String) { helperLog(message) }

private struct Command: Decodable {
    let version: Int
    let epoch: UInt32
    let enabled: Bool
    let usb: Bool?
    let contacts: [NativeTouchContact]

    var isValid: Bool {
        version == 1 && epoch != 0 && contacts.count <= 5 && contacts.allSatisfy(\.isValid)
            && Set(contacts.map(\.id)).count == contacts.count
    }
}

/// Runs only inside the guest. No listening socket and no changes to OS security policy.
@main
private enum TouchAgent {
    @MainActor static func main() {
        // USB publication callbacks need the main CFRunLoop as well as the
        // main actor used by contact handling.
        let application = NSApplication.shared
        application.setActivationPolicy(.accessory)
        Task { @MainActor in
            await run()
            application.terminate(nil)
        }
        application.run()
    }

    @MainActor private static func run() async {
        let parent = CommandLine.arguments.dropFirst().first.flatMap(Int32.init) ?? getppid()
        diagnostic("started (parent \(parent))")
        guard CommandLine.arguments.contains("--stdio") else { diagnostic("update the Henge sharing helper"); return }
        let connection = GuestConnection()
        await connection.start()
        let url = URL(string: "http://10.0.2.4/.henge/native-touch")!
        let state = AgentState()
        // A hung network operation must not leave fingers held in the guest.
        let watchdog = Task { @MainActor in
            while !Task.isCancelled {
                try? await Task.sleep(for: .milliseconds(100))
                if ProcessInfo.processInfo.systemUptime-state.lastCommand > 0.7 {
                    state.device?.releaseAll(); state.neutralRequired = true
                }
                if getppid() != parent || kill(parent, 0) != 0 { break }
            }
        }
        while getppid() == parent && kill(parent, 0) == 0 {
            do {
                var request = URLRequest(url: url)
                request.cachePolicy = .reloadIgnoringLocalCacheData
                let (data, response) = try await connection.data(for: request)
                guard (response as? HTTPURLResponse)?.statusCode == 200 else { throw URLError(.badServerResponse) }
                let command = try JSONDecoder().decode(Command.self, from: data)
                guard command.isValid else { throw URLError(.cannotParseResponse) }
                if command.epoch != state.generation {
                    diagnostic("command epoch \(command.epoch), enabled \(command.enabled), USB \(command.usb == true)")
                }
                state.lastCommand = ProcessInfo.processInfo.systemUptime
                if command.epoch != state.generation || !command.enabled {
                    await state.device?.stop(); state.device = nil; state.corehid = false
                    state.generation = command.epoch; state.failure = 0; state.reason = nil
                    state.waitingAccessibility = false; state.paneOpened = false; state.neutralRequired = true
                }
                guard command.enabled else { continue }
                /* A setup that stopped on Accessibility is not a failure to report yet:
                   the prompt is up, and the moment the permission is granted the same
                   command loop builds the device -- no Helper Update or toggle needed. */
                if state.device == nil && state.failure != 0 && state.waitingAccessibility && AXIsProcessTrusted() {
                    state.failure = 0; state.reason = nil; state.waitingAccessibility = false
                }
                if state.device == nil && state.failure == 0 {
                    if #available(macOS 27.2, *) {
                        state.display = CGMainDisplayID(); state.bounds = CGDisplayBounds(state.display)
                        // CoreHID first: a virtual digitizer macOS sets up itself, the way the
                        // machine's own touchscreen arrives -- DisplayIntegrated and the
                        // display's UUID travel on the device from creation, and the desktop
                        // is never asked to associate a USB transport. The USB touchscreen the
                        // host keeps attached takes over when this path cannot run.
                        let hid = SystemNativeTouchDevice(usb: nil)
                        hid.onFailure = { reason in
                            diagnostic("report failed: \(reason)"); state.failure = 5; state.reason = reason
                        }
                        var why = ""
                        do {
                            try await hid.start(displayID: state.display)
                            state.device = hid; state.corehid = true; state.reason = nil
                            diagnostic("touchscreen ready (CoreHID)")
                        } catch {
                            diagnostic("CoreHID setup failed: \(error)")
                            await hid.stop()
                            why = error.localizedDescription
                            if !AXIsProcessTrusted() {
                                // The prompt is up (start raised it). This is a wait, not a
                                // failure: leave the USB device out of it -- it is the path
                                // that has never been adopted, and its "no touch" would only
                                // bury the permission the session is asking for.
                                askForAccessibility(state)
                            }
                        }
                        if state.device == nil && !state.waitingAccessibility {
                            if command.usb == true {
                                diagnostic("falling back to the USB touchscreen")
                                let next = SystemNativeTouchDevice(usb: USBTouchTransport(connection: connection, epoch: command.epoch))
                                next.onFailure = { reason in
                                    diagnostic("report failed: \(reason)"); state.failure = 5; state.reason = reason
                                }
                                do {
                                    try await next.start(displayID: state.display)
                                    state.device = next; state.corehid = false; state.reason = nil
                                    diagnostic("touchscreen ready (USB)")
                                } catch {
                                    // The phase that ran out (attach, associate, adopt) is in the
                                    // error, and goes on to Henge: the engine cannot see it.
                                    diagnostic("setup failed: \(error)")
                                    await next.stop(); state.failure = 5
                                    state.reason = error.localizedDescription
                                }
                            } else {
                                state.failure = 5; state.reason = why
                            }
                        }
                    } else {
                        // Said once in the helper's own log: on a guest older than 27.2 the
                        // honest answer is this sentence, not a companion that says nothing.
                        state.failure = 3; state.reason = "this Mac is older than 27.2"
                        diagnostic("native touch needs macOS 27.2; this Mac is "
                            + ProcessInfo.processInfo.operatingSystemVersionString)
                    }
                }
                if state.device != nil && (CGMainDisplayID() != state.display || CGDisplayBounds(state.display) != state.bounds ||
                    (state.corehid && !AXIsProcessTrusted())) {
                    state.failure = 5
                    if state.corehid && !AXIsProcessTrusted() {
                        state.paneOpened = false /* the permission is gone; show the way back */
                        askForAccessibility(state)
                    }
                }
                if state.failure != 0 { await state.device?.stop(); state.device = nil }
                else {
                    if command.contacts.isEmpty { state.neutralRequired = false }
                    if !state.neutralRequired { state.device?.enqueue(command.contacts) }
                }
                var report = URLRequest(url: url)
                report.httpMethod = "PUT"
                // A failure carries the helper's sentence about it, so Henge's log says
                // which phase gave up instead of only that native touch is off. The
                // sentence is cut to fit the forwarder's body bound with the two
                // numbers in front of it.
                var said = ""
                if state.failure != 0, let reason = state.reason { said = " \(reason.prefix(48))" }
                report.httpBody = Data("\(state.generation) \(state.failure == 0 ? 2 : state.failure)\(said)".utf8)
                let (_, acknowledgment) = try await connection.data(for: report)
                guard (acknowledgment as? HTTPURLResponse)?.statusCode == 204 else { throw URLError(.badServerResponse) }
                state.lastError = nil
            } catch {
                let failure = error as NSError
                let message = "\(failure.domain) \(failure.code): \(failure.localizedDescription)"
                if state.lastError != message { diagnostic(message); state.lastError = message }
                await state.device?.stop(); state.device = nil; state.corehid = false
                state.generation = 0; state.waitingAccessibility = false; state.paneOpened = false; state.neutralRequired = true
                try? await Task.sleep(for: .milliseconds(250))
            }
        }
        watchdog.cancel()
        await state.device?.stop()
        await connection.close()
    }
}

@MainActor
private func askForAccessibility(_ state: AgentState) {
    state.failure = 5
    state.reason = "allow Henge Touch Agent in Accessibility"
    state.waitingAccessibility = true
    guard !state.paneOpened else { return }
    state.paneOpened = true
    /* macOS raises its own Accessibility prompt only when TCC can attribute the asking
       process; a companion without such a record gets no prompt and an empty pane, and
       the session would wait for a permission nothing offers. Open the pane directly,
       where the helper can be added by hand either way. */
    if let pane = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility") {
        NSWorkspace.shared.open(pane)
    }
    diagnostic("Accessibility is required for the touch helper: System Settings > Privacy & Security "
        + "> Accessibility > + > add Henge Touch Agent. The pane is open; touch starts as soon as it is allowed")
}

@MainActor
private final class AgentState {
    var device: SystemNativeTouchDevice?
    var corehid = false /* which path the device took: the Accessibility check only guards CoreHID */
    var generation: UInt32 = 0
    var display: CGDirectDisplayID = 0
    var bounds = CGRect.zero
    var failure = 0
    var reason: String?
    var waitingAccessibility = false /* the prompt is up; touch starts when the permission is granted */
    var paneOpened = false
    var neutralRequired = true
    var lastCommand = ProcessInfo.processInfo.systemUptime
    var lastError: String?
}
