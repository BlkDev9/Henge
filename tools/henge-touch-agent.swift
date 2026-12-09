import AppKit
import Foundation
import Darwin

/* The companion is started by the sharing helper with its standard I/O on /dev/null, so NSLog
   alone left no trace a person could read: a companion that never started, or died before its
   first NSLog, looked identical to one that was never launched. The same directory the sharing
   helper writes helper.log in is used here, and each line is flushed before the next, so a
   companion run by hand in Terminal leaves the line even if macOS kills it a moment later. */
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
        try? file.seekToEnd()
        try? file.write(contentsOf: data)
        try? file.close()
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
        // Before AppKit: a reason this process cannot start is the one line that was missing.
        helperLog("launching pid \(getpid()), parent \(getppid()), macOS "
            + ProcessInfo.processInfo.operatingSystemVersionString)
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
        // The companion dials Henge itself over one keep-alive connection, like the
        // sharing agent: the old requirement that it run under the helper's pipes with
        // --stdio is gone.
        let connection = GuestConnection()
        connection.start()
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
                    await state.device?.stop(); state.device = nil
                    state.generation = command.epoch; state.failure = 0; state.reason = nil; state.neutralRequired = true
                }
                guard command.enabled else { continue }
                if state.device == nil && state.failure == 0 {
                    if #available(macOS 27.2, *) {
                        if command.usb != true && !AXIsProcessTrusted() {
                            state.failure = 4; state.reason = "Accessibility is not allowed for the touch helper"
                        }
                        else {
                            diagnostic("configuring \(command.usb == true ? "USB" : "CoreHID") touch")
                            let transport = command.usb == true ? USBTouchTransport(connection: connection, epoch: command.epoch) : nil
                            let next = SystemNativeTouchDevice(usb: transport)
                            next.onFailure = { reason in
                                diagnostic("report failed: \(reason)"); state.failure = 5; state.reason = reason
                            }
                            do {
                                state.display = CGMainDisplayID(); state.bounds = CGDisplayBounds(state.display)
                                try await next.start(displayID: state.display)
                                state.device = next; state.reason = nil
                                diagnostic("touchscreen ready")
                            } catch {
                                // The phase that ran out (attach, associate, adopt) is in the
                                // error, and goes on to Henge: the engine cannot see it.
                                diagnostic("setup failed: \(error)")
                                await next.stop(); state.failure = 5
                                state.reason = error.localizedDescription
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
                    (command.usb != true && !AXIsProcessTrusted())) {
                    state.failure = 5
                }
                if state.failure != 0 { await state.device?.stop(); state.device = nil }
                else {
                    if command.contacts.isEmpty { state.neutralRequired = false }
                    if !state.neutralRequired { state.device?.enqueue(command.contacts) }
                }
                var report = URLRequest(url: url)
                report.httpMethod = "PUT"
                // A failure carries the helper's sentence about it, so Henge's log says
                // which phase gave up instead of only that native touch is off.
                var said = ""
                if state.failure != 0, let reason = state.reason { said = " \(reason.prefix(180))" }
                report.httpBody = Data("\(state.generation) \(state.failure == 0 ? 2 : state.failure)\(said)".utf8)
                let (_, acknowledgment) = try await connection.data(for: report)
                guard (acknowledgment as? HTTPURLResponse)?.statusCode == 204 else { throw URLError(.badServerResponse) }
                state.lastError = nil
            } catch {
                let failure = error as NSError
                let message = "\(failure.domain) \(failure.code): \(failure.localizedDescription)"
                if state.lastError != message { diagnostic(message); state.lastError = message }
                await state.device?.stop(); state.device = nil; state.generation = 0; state.neutralRequired = true
                try? await Task.sleep(for: .milliseconds(250))
            }
        }
        watchdog.cancel()
        await state.device?.stop()
        await connection.close()
    }
}

@MainActor
private final class AgentState {
    var device: SystemNativeTouchDevice?
    var generation: UInt32 = 0
    var display: CGDirectDisplayID = 0
    var bounds = CGRect.zero
    var failure = 0
    var reason: String?
    var neutralRequired = true
    var lastCommand = ProcessInfo.processInfo.systemUptime
    var lastError: String?
}
