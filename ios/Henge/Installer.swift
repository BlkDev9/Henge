import Foundation
import UIKit

extension MacOSRelease {
    /// A restore image the user brought in themselves instead of downloading from Apple, copied
    /// into the app's own folder first: the restore reads the image's zip hundreds of times over
    /// the hour it runs, so it must not be a security-scoped URL, or one a Files provider still has
    /// to fetch. The copy is checked, not assumed. A provider that handed over part of the file, or
    /// an iCloud item picked before it had finished downloading, used to arrive in the restore as a
    /// truncated archive (libzip's "possibly truncated or corrupted archive") and was reported as a
    /// bad IPSW after the pick had looked like it worked.
    static func imported(url: URL) async throws -> MacOSRelease {
        try await Task.detached(priority: .userInitiated) { try copyImport(from: url) }.value
    }

    /// The copy, its check, and the move into place, off the main actor.
    private static func copyImport(from url: URL) throws -> MacOSRelease {
        let fm = FileManager.default
        let scoped = url.startAccessingSecurityScopedResource()
        defer { if scoped { url.stopAccessingSecurityScopedResource() } }
        // An image in iCloud is a placeholder until it is fetched, and copying one gives the
        // placeholder, not the image: ask for it, and give it a few minutes to arrive.
        if (try? url.resourceValues(forKeys: [.isUbiquitousItemKey]))?.isUbiquitousItem == true {
            try? fm.startDownloadingUbiquitousItem(at: url)
            for _ in 0..<600 {
                let status = try? url.resourceValues(forKeys: [.ubiquitousItemDownloadingStatusKey]).ubiquitousItemDownloadingStatus
                if status == .current { break }
                Thread.sleep(forTimeInterval: 0.5)
            }
        }
        let size = (try? url.resourceValues(forKeys: [.fileSizeKey]))?.fileSize ?? 0
        try fm.createDirectory(at: Installer.imageDirectory, withIntermediateDirectories: true)
        Machines.excludeFromBackup(Installer.imageDirectory)
        let dest = Installer.imageDirectory.appendingPathComponent("imported.ipsw")
        let part = dest.appendingPathExtension("part")
        try? fm.removeItem(at: part)
        do {
            try fm.copyItem(at: url, to: part)
        } catch {
            throw failure("That file could not be copied: \(error.localizedDescription). If it is in iCloud Drive, download it in Files first.")
        }
        let copied = (try? part.resourceValues(forKeys: [.fileSizeKey]))?.fileSize ?? 0
        if size > 0 && copied != size {
            try? fm.removeItem(at: part)
            throw failure("Only \(ByteText.string(UInt64(copied))) of \(ByteText.string(UInt64(size))) was copied: the file changed while it was being read, or this \(Device.name) ran out of space. Free some space and try again.")
        }
        if let problem = zipProblem(part) {
            HengeLog.log("install", "import refused: \(copied) bytes; \(problem)")
            try? fm.removeItem(at: part)
            throw failure("That file is not a complete restore image: \(problem). Download it again, or let Henge download the version in Install.")
        }
        do {
            // Only a file that passed the check replaces the last one: a pick that arrived in part
            // must not take a good image with it.
            try? fm.removeItem(at: dest)
            try fm.moveItem(at: part, to: dest)
        } catch {
            throw failure("The image could not be kept: \(error.localizedDescription).")
        }
        HengeLog.log("install", "imported \(url.lastPathComponent), \(copied) bytes")
        return MacOSRelease(id: "imported", name: url.deletingPathExtension().lastPathComponent,
                            url: url, bytes: Int64(copied),
                            note: "Imported from a file on this device.")
    }

    /// What is wrong with a restore image's zip, or nil when its directory is where its end record
    /// says it is. The restore reads the image with libzip, which looks for the end record in the
    /// file's last 64 KB and follows it to the central directory; a copy that a Files provider handed
    /// over in part has the size but not the bytes, and every such image comes back as libzip's
    /// "possibly truncated or corrupted archive" (its error 35) only once the restore has begun.
    ///
    /// The check is the reading libzip does: the end record gives the directory's offset and size
    /// (zip64 puts those in its own record, named by the locator just before the end record), the
    /// directory has to end exactly where that trailer starts, and it has to open with a central
    /// header. Scanning the tail for the end record's four-byte signature alone is not enough: those
    /// bytes also occur in an image's compressed data, so a short copy can show one.
    fileprivate static func zipProblem(_ file: URL) -> String? {
        guard let h = try? FileHandle(forReadingFrom: file) else { return "it could not be opened" }
        defer { try? h.close() }
        guard let end = try? h.seekToEnd() else { return "it could not be read" }
        let size = Int64(clamping: end)
        guard size >= 22 else { return "it is shorter than a zip's end record" }
        let window = min(size, 66_000)
        guard (try? h.seek(toOffset: UInt64(size - window))) != nil,
              let tail = try? h.read(upToCount: Int(window)), tail.count >= 22 else { return "it could not be read" }
        let bytes = [UInt8](tail)
        let base = size - Int64(bytes.count)
        var sawRecord = false
        // Backwards from the last place a 22-byte end record can start, as a reader scans for it.
        for at in stride(from: bytes.count - 22, through: 0, by: -1) {
            guard has(bytes, at, endMagic), let length = le(bytes, at + 12, 4), let offset = le(bytes, at + 16, 4) else { continue }
            sawRecord = true
            let recordAt = base + Int64(at)
            // zip64 writes its own end record before the locator that names it (and before this one).
            var trailer = recordAt
            var directoryLength = length
            var directoryOffset = offset
            if has(bytes, at - 20, locatorMagic), let record64 = le(bytes, at - 12, 8), record64 <= recordAt,
               let head = read(h, at: record64, count: 56), has([UInt8](head), 0, zip64Magic),
               let zLength = le([UInt8](head), 40, 8), let zOffset = le([UInt8](head), 48, 8) {
                trailer = record64
                directoryLength = zLength
                directoryOffset = zOffset
            }
            guard directoryOffset + directoryLength == trailer else { continue }
            guard let head = read(h, at: directoryOffset, count: 4), [UInt8](head) == centralMagic else {
                return "its directory is not at byte \(directoryOffset), where its end record says it is"
            }
            guard let first = read(h, at: 0, count: 4), [UInt8](first) == localMagic else {
                return "it does not begin with a zip's first file"
            }
            // A zip of something else is the other way a pick fails: a restore image has
            // BuildManifest.plist at its root. The names are read from the directory just walked.
            if let names = zipNames(h, at: directoryOffset, length: directoryLength),
               !names.contains("BuildManifest.plist") && !names.contains("Restore.plist") {
                return "it is a zip, but not a restore image: it has no BuildManifest.plist"
            }
            return nil
        }
        return sawRecord
            ? "its end record names a directory that does not end where the record starts, so the file did not arrive whole"
            : "no zip end record is in its last 66,000 bytes, so the file is short or is not a zip"
    }

    /// The names in a central directory, when the whole of it parses; nil when it does not, so a
    /// directory this does not understand is not mistaken for a zip without a manifest.
    private static func zipNames(_ h: FileHandle, at: Int64, length: Int64) -> Set<String>? {
        guard length > 0, length <= 8 << 20, let data = read(h, at: at, count: Int(length)) else { return nil }
        let dir = [UInt8](data)
        var names: Set<String> = []
        var p = 0
        while p + 46 <= dir.count {
            guard has(dir, p, centralMagic),
                  let nameLength = le(dir, p + 28, 2), let extraLength = le(dir, p + 30, 2),
                  let commentLength = le(dir, p + 32, 2), p + 46 + Int(nameLength) <= dir.count else { return nil }
            let name = String(decoding: dir[(p + 46)..<(p + 46 + Int(nameLength))], as: UTF8.self)
            names.insert(name)
            p += 46 + Int(nameLength) + Int(extraLength) + Int(commentLength)
            if p > dir.count { return nil }
        }
        return p == dir.count && !names.isEmpty ? names : nil
    }

    private static let endMagic: [UInt8] = [0x50, 0x4b, 0x05, 0x06]      // end of central directory
    private static let zip64Magic: [UInt8] = [0x50, 0x4b, 0x06, 0x06]   // zip64 end of central directory
    private static let locatorMagic: [UInt8] = [0x50, 0x4b, 0x06, 0x07] // ... and its locator
    private static let centralMagic: [UInt8] = [0x50, 0x4b, 0x01, 0x02] // a central directory entry
    private static let localMagic: [UInt8] = [0x50, 0x4b, 0x03, 0x04]   // a file's own header

    /// Four bytes at `at`, or false when they are not there.
    private static func has(_ b: [UInt8], _ at: Int, _ magic: [UInt8]) -> Bool {
        at >= 0 && at + magic.count <= b.count && b[at..<at + magic.count].elementsEqual(magic)
    }

    /// A little-endian unsigned field, or nil when it is not there or does not fit a file offset.
    private static func le(_ b: [UInt8], _ at: Int, _ count: Int) -> Int64? {
        guard at >= 0, at + count <= b.count else { return nil }
        var v: UInt64 = 0
        for i in 0..<count { v |= UInt64(b[at + i]) << (8 * UInt64(i)) }
        return v <= UInt64(Int64.max) ? Int64(v) : nil
    }

    /// `count` bytes at a file offset, or nil when the file ends first.
    private static func read(_ h: FileHandle, at: Int64, count: Int) -> Data? {
        guard at >= 0, (try? h.seek(toOffset: UInt64(at))) != nil else { return nil }
        return try? h.read(upToCount: count)
    }

    private static func failure(_ text: String) -> NSError {
        NSError(domain: "Henge", code: 3, userInfo: [NSLocalizedDescriptionKey: text])
    }
}

/// A macOS restore image Apple publishes for virtual Macs (VirtualMac2,1).
struct MacOSRelease: Identifiable, Hashable, Sendable {
    let id: String        // build
    let name: String
    let url: URL
    let bytes: Int64
    let note: String
    /// Room the new Mac takes once installed and set up, with a margin for its first updates and caches
    /// (installed and set up on the Mac in phone mode: Sonoma 21 GB, Ventura 19 GB).
    var macBytes: Int64 = 24 << 30

    /// The builds offered, oldest first. Apple's catalog (mesu.apple.com) only lists the newest;
    /// these are the same images from Apple's CDN, and Apple still signs them for virtual Macs.
    static let all: [MacOSRelease] = [
        /* macOS Monterey 12.6 (21G115, 2022FallFCS/fullrestores/012-40537/0EC7C669-13E9-49FB-BD64-9EECC1D174B2) installs and boots,
           but its GPU driver (protocol 0x1f) never starts WindowServer's GPU work under Henge yet: not offered until it does. */
        MacOSRelease(id: "22G120", name: "macOS Ventura 13.6",
                     url: URL(string: "https://updates.cdn-apple.com/2023FallFCS/fullrestores/042-55833/C0830847-A2F8-458F-B680-967991820931/UniversalMac_13.6_22G120_Restore.ipsw")!,
                     bytes: 12_297 << 20, note: "The smallest download (and about 35 GB in all), for devices short on storage.", macBytes: 23 << 30),
        MacOSRelease(id: "23G93", name: "macOS Sonoma 14.6.1",
                     url: URL(string: "https://updates.cdn-apple.com/2024SummerFCS/fullrestores/062-52859/932E0A8F-6644-4759-82DA-F8FA8DEA806A/UniversalMac_14.6.1_23G93_Restore.ipsw")!,
                     bytes: 14_106 << 20, note: "A smaller download than Sequoia (and about 40 GB in all).", macBytes: 26 << 30),
        MacOSRelease(id: "24G90", name: "macOS Sequoia 15.6.1",
                     url: URL(string: "https://updates.cdn-apple.com/2025SummerFCS/fullrestores/093-10809/CFD6DD38-DAF0-40DA-854F-31AAD1294C6F/UniversalMac_15.6.1_24G90_Restore.ipsw")!,
                     bytes: 16_035 << 20, note: "Recommended: the version Henge is tested with."),
        MacOSRelease(id: "25G83", name: "macOS Tahoe 26.6.2",
                     url: URL(string: "https://updates.cdn-apple.com/2026SummerFCS/fullrestores/140-75212/A2A24B94-1FC1-45A3-93F7-C51B02AF1F4D/UniversalMac_26.6.2_25G83_Restore.ipsw")!,
                     bytes: 18_856 << 20, note: "Installs and runs on iPhone. Its first setup is slow: creating the account can take 10 minutes."),
        MacOSRelease(id: "26B123", name: "macOS 27.2",
                     url: URL(string: "https://updates.cdn-apple.com/2026FallFCS/c9671975-52db-4fb5-9af2-00217169ba8d/UniversalMac_27.2_26B123_Restore.ipsw")!,
                     bytes: 24_409 << 20, note: "The newest. Installs and runs on iPhone, but it's the slowest here."),
    ]

    /// Selected in the Install tab when nothing is downloaded yet: the one Henge is tested with most.
    static let recommended = all.first { $0.id == "24G90" } ?? all[0]
}

/// Downloads a restore image and installs it on a new virtual Mac, on the
/// iPhone: the machine boots its ROM in DFU mode and the restore runs over its
/// USB port, as Virtualization.framework's installer does on a Mac.
@MainActor
final class Installer: NSObject, ObservableObject {
    static let shared = Installer()
    static let supportedDiskGiB = [64, 128, 256, 512]
    static let defaultDiskGiB = 128

    enum Phase: Equatable {
        case idle
        case checking
        case downloading
        case preparing
        case installing
        case done(String)
        case failed(String)
    }

    @Published private(set) var phase: Phase = .idle
    @Published private(set) var received: Int64 = 0
    @Published private(set) var expected: Int64 = 0
    @Published private(set) var step: Int = 0
    @Published private(set) var stepProgress: Double = 0
    @Published private(set) var machineName = ""

    /* Background time, so a moment out of the foreground (a notification, iPhone Mirroring reconnecting)
       does not suspend the restore at once; iOS gives about 30 s. */
    private var grace = UIBackgroundTaskIdentifier.invalid

    var busy: Bool {
        switch phase {
        case .checking, .downloading, .preparing, .installing: return true
        default: return false
        }
    }

    nonisolated static var imageDirectory: URL { Machines.root.appendingPathComponent("Restore images", isDirectory: true) }
    nonisolated static func imagePath(_ r: MacOSRelease) -> URL { imageDirectory.appendingPathComponent("\(r.id).ipsw") }

    /// The size of the image on this iPhone, if a whole one is there (the listed sizes are rounded).
    static func imageSize(_ r: MacOSRelease) -> Int64? {
        let values = try? imagePath(r).resourceValues(forKeys: [.fileSizeKey])
        guard let size = values?.fileSize, Int64(size) > r.bytes / 2 else { return nil }
        return Int64(size)
    }

    static func haveImage(_ r: MacOSRelease) -> Bool { imageSize(r) != nil }

    static func deleteImage(_ r: MacOSRelease) {
        try? FileManager.default.removeItem(at: imagePath(r))
        try? FileManager.default.removeItem(at: partPath(r))
    }
    /// Where a download in progress (or stopped partway) is kept.
    nonisolated static func partPath(_ r: MacOSRelease) -> URL { imageDirectory.appendingPathComponent("\(r.id).ipsw.part") }
    /// Bytes of a download that stopped partway, or nil.
    static func partSize(_ r: MacOSRelease) -> Int64? {
        let n = RangedDownload.size(of: partPath(r))
        return n > 0 ? n : nil
    }

    /// Free space an install takes: the new Mac's disk, and the download if it is not here yet.
    static func spaceNeeded(_ r: MacOSRelease) -> Int64 { (haveImage(r) ? 0 : max(r.bytes - (partSize(r) ?? 0), 0)) + r.macBytes }

    func reset() { if !busy { phase = .idle } }

    private func endGrace() {
        guard grace != .invalid else { return }
        UIApplication.shared.endBackgroundTask(grace)
        grace = .invalid
    }

    func start(_ release: MacOSRelease, name: String, ramMB: Int, cpus: Int, keepImage: Bool, diskGiB: Int) {
        guard !busy else { return }
        guard Self.supportedDiskGiB.contains(diskGiB) else {
            phase = .failed("Unsupported disk size. Choose 64, 128, 256 or 512 GiB.")
            return
        }
        phase = .checking
        machineName = name
        UIApplication.shared.isIdleTimerDisabled = true // the screen locking would suspend the download and the restore
        grace = UIApplication.shared.beginBackgroundTask(withName: "Henge install") {
            MainActor.assumeIsolated { Installer.shared.endGrace() }
        }
        Task {
            defer { UIApplication.shared.isIdleTimerDisabled = false; endGrace() }
            var made: VirtualMac?
            do {
                try checkSpace(release)
                let rom = try await BootROM.file() // before the long download, so a problem shows up at once
                HengeLog.log("install", "boot ROM ready")
                let ipsw = try await download(release)
                try checkImage(ipsw, release.name)
                phase = .preparing
                var mac = try prepare(name: name, ramMB: ramMB, rom: rom, diskGiB: diskGiB)
                mac.osName = release.name
                made = mac
                phase = .installing
                try await install(mac, ipsw: ipsw, cpus: cpus)
                if !keepImage { try? FileManager.default.removeItem(at: ipsw) }
                HengeLog.log("install", "\(name): installed \(release.name)")
                phase = .done("\(release.name) is installed on \(name). Quit Henge (swipe it away) and open it again, then tap Start.")
            } catch {
                HengeLog.log("install", "failed: \(error.localizedDescription)")
                // A half-installed Mac is no use, and its disk can be many gigabytes. The download stays.
                if let made, henge_vm_state() != 1 { try? FileManager.default.removeItem(at: made.directory) }
                phase = .failed(error.localizedDescription)
            }
        }
    }

    /// The image a restore is about to read, checked as a whole zip. A download that stopped, or a
    /// pick that a Files provider handed over in part, fails here in a second rather than as libzip's
    /// error 35 after the machine has booted and the restore has begun.
    private func checkImage(_ url: URL, _ name: String) throws {
        guard let problem = MacOSRelease.zipProblem(url) else { return }
        let bytes = (try? url.resourceValues(forKeys: [.fileSizeKey]))?.fileSize ?? 0
        HengeLog.log("install", "image refused: \(url.path) (\(bytes) bytes); \(problem)")
        throw message("\(name) is not a complete restore image: \(problem). Delete it and download it again.")
    }

    private func checkSpace(_ r: MacOSRelease) throws {
        let free = (try? URL(fileURLWithPath: NSHomeDirectory()).resourceValues(forKeys: [.volumeAvailableCapacityForImportantUsageKey]))?
            .volumeAvailableCapacityForImportantUsage ?? 0
        let needed = Self.spaceNeeded(r)
        if free > 0 && free < needed {
            throw message("This install needs about \(ByteText.string(UInt64(needed))) free; this \(Device.name) has \(ByteText.string(UInt64(free))).")
        }
    }

    // MARK: Download

    private func download(_ r: MacOSRelease) async throws -> URL {
        let dest = Self.imagePath(r)
        try FileManager.default.createDirectory(at: Self.imageDirectory, withIntermediateDirectories: true)
        Machines.excludeFromBackup(Self.imageDirectory)
        if Self.haveImage(r) {
            HengeLog.log("install", "using the downloaded \(r.name)")
            return dest
        }
        phase = .downloading
        // Into a .part file next to where it ends up: an interrupted download (no network, Henge closed or killed)
        // goes on from where it stopped next time, and Install's trash button deletes a partial one too (#58).
        let part = Self.partPath(r)
        received = RangedDownload.size(of: part)
        expected = r.bytes
        if received > 0 { HengeLog.log("install", "going on with \(r.name)'s download from \(ByteText.string(UInt64(received)))") }
        HengeLog.log("install", "downloading \(r.url.absoluteString)")
        for attempt in 1...20 {
            let d = RangedDownload(url: r.url, part: part) { have, total in
                Task { @MainActor in
                    Installer.shared.received = have
                    if total > 0 { Installer.shared.expected = total }
                }
            }
            do {
                try await d.run()
                try? FileManager.default.removeItem(at: dest)
                try FileManager.default.moveItem(at: part, to: dest)
                return dest
            } catch {
                if Task.isCancelled || attempt == 20 { throw error }
                HengeLog.log("install", "download interrupted (\(error.localizedDescription)) at \(ByteText.string(UInt64(RangedDownload.size(of: part)))); going on")
                try await Task.sleep(nanoseconds: 3_000_000_000)
            }
        }
        throw message("The download kept failing.")
    }


    // MARK: The new machine

    private func prepare(name: String, ramMB: Int, rom: URL, diskGiB: Int) throws -> VirtualMac {
        guard Self.supportedDiskGiB.contains(diskGiB) else { throw message("Unsupported disk size.") }
        let capacity = Int64(diskGiB) << 30
        // A new machine identity, as VZMacMachineIdentifier makes one: a random ECID.
        let ecid = UInt64.random(in: 1 << 40 ..< 1 << 62)
        var mac = VirtualMac(name: name, ecid: ecid, seed: 0, ramMB: ramMB, diskBytes: capacity)
        (mac.screenWidth, mac.screenHeight) = Device.fittingScreen
        let fm = FileManager.default
        try fm.createDirectory(at: mac.directory, withIntermediateDirectories: true)
        Machines.excludeFromBackup(Machines.root)
        try? fm.removeItem(at: mac.rom)
        try fm.copyItem(at: rom, to: mac.rom)
        guard fm.createFile(atPath: mac.disk.path, contents: nil) else { throw message("Cannot create the disk.") }
        let h = try FileHandle(forWritingTo: mac.disk)
        defer { try? h.close() }
        try h.truncate(atOffset: UInt64(capacity)) // sparse: blocks are only used as macOS writes them
        try h.close()
        let diskSize = try fm.attributesOfItem(atPath: mac.disk.path)[.size] as? NSNumber
        guard diskSize?.int64Value == capacity else { throw message("Could not create the selected disk size.") }
        guard henge_make_aux(mac.aux.path) == 0 else { throw message("Cannot create the auxiliary storage.") }
        let info: [String: Any] = ["name": name, "ecid": ecid, "seed": 0, "ramMB": ramMB]
        try JSONSerialization.data(withJSONObject: info).write(to: mac.directory.appendingPathComponent("machine.json"))
        HengeLog.log("install", "new machine \(name): ECID \(ecid), \(diskGiB) GiB sparse disk")
        return mac
    }

    // MARK: The restore

    private func install(_ mac: VirtualMac, ipsw: URL, cpus: Int) async throws {
        guard JITBootstrap.ready else { throw message("Turn on JIT first: the installer runs the Mac's own restore system, which needs it.") }
        // The restore needs 2 GB, whatever the Mac is set to use afterwards, and gets at most 4 GB: the restore system
        // caches the ~15 GB it writes, so it fills all the memory it is given, and 10 GB of a 12 GB iPhone's RAM in use
        // (it is outside Henge's footprint, so iOS does not stop it) stalls the whole phone two thirds of the way through.
        var restoring = mac
        restoring.ramMB = min(max(mac.ramMB, 2048), 4096)
        let ram = GuestMemory.prepare(restoring)
        guard ram >= 2048 else { throw message("Installing needs a few more GB of free storage for the Mac's memory.") }
        setenv("HV_WRITE_CACHE", "0", 1) // the ~15 GB the restore writes goes straight to storage (host/disk.c); this process runs no other Mac
        let work = mac.directory.appendingPathComponent("restore", isDirectory: true)
        try FileManager.default.createDirectory(at: work, withIntermediateDirectories: true)
        var buffer = [CChar](repeating: 0, count: 256)
        let rc = henge_vm_install(mac.rom.path, mac.disk.path, mac.aux.path, mac.ecid, ipsw.path, work.path, ram, Int32(cpus),
                                  &buffer, buffer.count)
        if rc != 0 { throw message(String(cString: buffer)) }
        while true {
            try await Task.sleep(nanoseconds: 1_000_000_000)
            step = Int(henge_install_step())
            stepProgress = henge_install_progress()
            if step == 100 { break }
            if step == 101 { throw message("The restore failed. The log (Settings, or Documents/henge.log) says why.") }
            if henge_vm_state() == 2 && step < 100 {
                // The restore ends with the machine restarting, and idevicerestore finishes a
                // little after; a stop with no result after that is a failure.
                for _ in 0..<90 where henge_install_step() < 100 { try await Task.sleep(nanoseconds: 1_000_000_000) }
                if henge_install_step() == 100 { break }
                throw message("The machine stopped during the restore (\(String(cString: henge_vm_exit_reason()))).")
            }
        }
        // In the list before anything else: stopping the restore system can take a while, and if Henge is
        // stopped meanwhile (the phone locked) a finished Mac must not be left on the disk unlisted.
        try? (mac.osName ?? "").write(to: mac.directory.appendingPathComponent(Machines.installedMarker), atomically: true, encoding: .utf8)
        Machines.shared.add(mac)
        HengeLog.log("install", "\(mac.name): restore finished, added to the Macs")
        if henge_vm_state() == 1 { henge_vm_stop() }
        try? FileManager.default.removeItem(at: work)
    }

    static func stepName(_ step: Int) -> String {
        switch step {
        case 0: return "Finding the Mac"
        case 1: return "Starting the installer"
        case 2: return "Writing macOS"
        case 3: return "Checking macOS"
        case 4: return "Installing firmware"
        case 6, 7: return "Installing system files"
        default: return "Installing"
        }
    }

    private func message(_ text: String) -> NSError {
        NSError(domain: "Henge", code: 2, userInfo: [NSLocalizedDescriptionKey: text])
    }
}

