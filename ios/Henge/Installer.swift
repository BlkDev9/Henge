import Compression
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
        // What the list calls it: the macOS name for the version its manifest carries, not
        // the file's own name (an image whose manifest cannot be read keeps that name).
        return MacOSRelease(id: "imported", name: importedName(dest) ?? url.deletingPathExtension().lastPathComponent,
                            url: url, bytes: Int64(copied))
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
        var missing: String?
        guard let directory = zipDirectory(h, bytes, size - Int64(bytes.count), missing: &missing) else { return missing }
        guard let head = read(h, at: directory.offset, count: 4), [UInt8](head) == centralMagic else {
            return "its directory is not at byte \(directory.offset), where its end record says it is"
        }
        guard let first = read(h, at: 0, count: 4), [UInt8](first) == localMagic else {
            return "it does not begin with a zip's first file"
        }
        // A zip of something else is the other way a pick fails: a restore image has
        // BuildManifest.plist at its root. The names are read from the directory just walked.
        if let entries = zipEntries(h, at: directory.offset, length: directory.length),
           entries["BuildManifest.plist"] == nil && entries["Restore.plist"] == nil {
            return "it is a zip, but not a restore image: it has no BuildManifest.plist"
        }
        return nil
    }

    /// Where a zip's central directory is, from its end record in the last 66,000 bytes: its
    /// offset and length, or nil. A candidate whose directory does not end where its record
    /// starts is passed over for an earlier one — a compressed block can hold the record's four
    /// bytes — and `missing` says what is wrong when no candidate holds.
    private static func zipDirectory(_ h: FileHandle, _ bytes: [UInt8], _ base: Int64,
                                     missing: inout String?) -> (offset: Int64, length: Int64)? {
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
            return (directoryOffset, directoryLength)
        }
        missing = sawRecord
            ? "its end record names a directory that does not end where the record starts, so the file did not arrive whole"
            : "no zip end record is in its last 66,000 bytes, so the file is short or is not a zip"
        return nil
    }

    /// One entry in a zip's central directory: how its bytes are packed (0 as they are, 8
    /// deflated), how big they are packed and whole, and where its own header starts.
    private struct ZipEntry {
        let method: Int
        let packed: Int64
        let whole: Int64
        let header: Int64
    }

    /// The entries in a central directory, by name, when the whole of it parses; nil when it
    /// does not, so a directory this does not understand is not mistaken for a zip without a
    /// manifest.
    private static func zipEntries(_ h: FileHandle, at: Int64, length: Int64) -> [String: ZipEntry]? {
        guard length > 0, length <= 8 << 20, let data = read(h, at: at, count: Int(length)) else { return nil }
        let dir = [UInt8](data)
        var entries: [String: ZipEntry] = [:]
        var p = 0
        while p + 46 <= dir.count {
            guard has(dir, p, centralMagic),
                  let method = le(dir, p + 10, 2), let packed = le(dir, p + 20, 4), let whole = le(dir, p + 24, 4),
                  let nameLength = le(dir, p + 28, 2), let extraLength = le(dir, p + 30, 2),
                  let commentLength = le(dir, p + 32, 2), let header = le(dir, p + 42, 4),
                  p + 46 + Int(nameLength) + Int(extraLength) <= dir.count else { return nil }
            let name = String(decoding: dir[(p + 46)..<(p + 46 + Int(nameLength))], as: UTF8.self)
            // zip64 puts the fields that do not fit in the standard header (a size or an offset
            // past 4 GB) in an extra field of its own, in that order and only where the
            // standard field is all ones: the whole size, the packed size, then the offset.
            var packedSize = packed, wholeSize = whole, headerAt = header
            var e = p + 46 + Int(nameLength)
            let extraEnd = e + Int(extraLength)
            while e + 4 <= extraEnd {
                guard let id = le(dir, e, 2), let size = le(dir, e + 2, 2), e + 4 + Int(size) <= extraEnd else { break }
                if id == 1 {
                    var q = e + 4
                    if whole == 0xffff_ffff, q + 8 <= extraEnd, let v = le(dir, q, 8) { wholeSize = v; q += 8 }
                    if packed == 0xffff_ffff, q + 8 <= extraEnd, let v = le(dir, q, 8) { packedSize = v; q += 8 }
                    if header == 0xffff_ffff, q + 8 <= extraEnd, let v = le(dir, q, 8) { headerAt = v }
                }
                e += 4 + Int(size)
            }
            entries[name] = ZipEntry(method: Int(method), packed: packedSize, whole: wholeSize, header: headerAt)
            p += 46 + Int(nameLength) + Int(extraLength) + Int(commentLength)
            if p > dir.count { return nil }
        }
        return p == dir.count && !entries.isEmpty ? entries : nil
    }

    /// One member's bytes, unpacked: nil when the entry is packed in another way (only stored
    /// and deflated are, as libzip writes them), is larger than 64 MB, or is not all there.
    private static func zipMember(_ h: FileHandle, _ entry: ZipEntry) -> Data? {
        guard entry.method == 0 || entry.method == 8,
              entry.packed > 0, entry.packed <= 64 << 20, entry.whole > 0, entry.whole <= 64 << 20 else { return nil }
        // The local header's name and extra fields can differ in length from the directory's:
        // the bytes start after the local ones.
        guard let local = read(h, at: entry.header, count: 30), local.count == 30 else { return nil }
        let head = [UInt8](local)
        guard has(head, 0, localMagic), let nameLength = le(head, 26, 2), let extraLength = le(head, 28, 2) else { return nil }
        guard let packed = read(h, at: entry.header + 30 + nameLength + extraLength, count: Int(entry.packed)),
              Int64(packed.count) == entry.packed else { return nil }
        if entry.method == 0 { return packed }
        var whole = [UInt8](repeating: 0, count: Int(entry.whole))
        let got = packed.withUnsafeBytes { (source: UnsafeRawBufferPointer) -> Int in
            guard let start = source.bindMemory(to: UInt8.self).baseAddress else { return 0 }
            return compression_decode_buffer(&whole, whole.count, start, packed.count, nil, COMPRESSION_ZLIB)
        }
        return Int64(got) == entry.whole ? Data(whole) : nil
    }

    /// The macOS version and build a restore image carries, from its Restore.plist (or its
    /// BuildManifest.plist, when that is not there): ("15.6.1", "24G90"), or nil when neither
    /// can be read. The image is read here, without the restore library's help: the zip's own
    /// directory names the entry, and its bytes are unpacked with the system's zlib.
    static func manifest(_ file: URL) -> (version: String, build: String)? {
        guard let h = try? FileHandle(forReadingFrom: file) else { return nil }
        defer { try? h.close() }
        guard let end = try? h.seekToEnd() else { return nil }
        let size = Int64(clamping: end)
        guard size >= 22 else { return nil }
        let window = min(size, 66_000)
        guard (try? h.seek(toOffset: UInt64(size - window))) != nil,
              let tail = try? h.read(upToCount: Int(window)), tail.count >= 22 else { return nil }
        let bytes = [UInt8](tail)
        var missing: String?
        guard let directory = zipDirectory(h, bytes, size - Int64(bytes.count), missing: &missing),
              let entries = zipEntries(h, at: directory.offset, length: directory.length) else { return nil }
        for name in ["Restore.plist", "BuildManifest.plist"] {
            guard let entry = entries[name], let data = zipMember(h, entry),
                  let plist = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil),
                  let dict = plist as? [String: Any],
                  let version = dict["ProductVersion"] as? String, !version.isEmpty,
                  let build = dict["ProductBuildVersion"] as? String, !build.isEmpty else { continue }
            return (version, build)
        }
        return nil
    }

    /// What the Install list calls a macOS version, as the released images are named
    /// ("macOS Sequoia 15.6.1"), or its version alone for one this does not know the
    /// name of ("macOS 15.7").
    static func name(forVersion version: String) -> String {
        switch Int(version.split(separator: ".").first ?? "") ?? 0 {
        case 12: return "macOS Monterey \(version)"
        case 13: return "macOS Ventura \(version)"
        case 14: return "macOS Sonoma \(version)"
        case 15: return "macOS Sequoia \(version)"
        case 26: return "macOS Tahoe \(version)"
        case 27: return "macOS Golden Gate \(version)"
        default: return "macOS \(version)"
        }
    }

    /// What the Install list calls an image brought in from a file: the macOS name for the
    /// version in its manifest, as the released images are named ("macOS Sequoia 15.6.1"). Nil
    /// when the manifest cannot be read: the list keeps the file's own name.
    static func importedName(_ file: URL) -> String? {
        guard let found = manifest(file) else { return nil }
        return name(forVersion: found.version)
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
    /// Room the new Mac takes once installed and set up, with a margin for its first updates and caches
    /// (installed and set up on the Mac in phone mode: Sonoma 21 GB, Ventura 19 GB).
    var macBytes: Int64 = 24 << 30

    /// Only the restore builds whose kernels the account compatibility has verified handler
    /// profiles and login tests for (24G90, 25G83, 26B123). Other builds keep the true answer.
    var supportsSoftwareCompatibility: Bool { ["24G90", "25G83", "26B123"].contains(id) }

    /// The builds offered out of the box, oldest first: the same images from Apple's CDN, and
    /// Apple still signs them for virtual Macs. Apple's catalog (mesu.apple.com) lists only
    /// the newest, which the Install list adds from it when it is not one of these.
    static let all: [MacOSRelease] = [
        /* macOS Monterey 12.6 (21G115, 2022FallFCS/fullrestores/012-40537/0EC7C669-13E9-49FB-BD64-9EECC1D174B2) installs and boots,
           but its GPU driver (protocol 0x1f) never starts WindowServer's GPU work under Henge yet: not offered until it does. */
        MacOSRelease(id: "22G120", name: "macOS Ventura 13.6",
                     url: URL(string: "https://updates.cdn-apple.com/2023FallFCS/fullrestores/042-55833/C0830847-A2F8-458F-B680-967991820931/UniversalMac_13.6_22G120_Restore.ipsw")!,
                     bytes: 12_297 << 20, macBytes: 23 << 30),
        MacOSRelease(id: "23G93", name: "macOS Sonoma 14.6.1",
                     url: URL(string: "https://updates.cdn-apple.com/2024SummerFCS/fullrestores/062-52859/932E0A8F-6644-4759-82DA-F8FA8DEA806A/UniversalMac_14.6.1_23G93_Restore.ipsw")!,
                     bytes: 14_106 << 20, macBytes: 26 << 30),
        MacOSRelease(id: "24G90", name: "macOS Sequoia 15.6.1",
                     url: URL(string: "https://updates.cdn-apple.com/2025SummerFCS/fullrestores/093-10809/CFD6DD38-DAF0-40DA-854F-31AAD1294C6F/UniversalMac_15.6.1_24G90_Restore.ipsw")!,
                     bytes: 16_035 << 20),
        MacOSRelease(id: "25G83", name: "macOS Tahoe 26.6.2",
                     url: URL(string: "https://updates.cdn-apple.com/2026SummerFCS/fullrestores/140-75212/A2A24B94-1FC1-45A3-93F7-C51B02AF1F4D/UniversalMac_26.6.2_25G83_Restore.ipsw")!,
                     bytes: 18_856 << 20),
        MacOSRelease(id: "26B123", name: "macOS Golden Gate 27.2",
                     url: URL(string: "https://updates.cdn-apple.com/2026FallFCS/c9671975-52db-4fb5-9af2-00217169ba8d/UniversalMac_27.2_26B123_Restore.ipsw")!,
                     bytes: 24_409 << 20),
    ]

    /// Selected in the Install tab when nothing is downloaded yet: the one Henge is tested with most.
    static let recommended = all.first { $0.id == "24G90" } ?? all[0]

    /// Apple's catalog of the restore images a virtual Mac installs from (mesu.apple.com,
    /// com_apple_macOSIPSW): it lists only the newest Apple publishes, per product, and the
    /// list below is the builds already known by build.
    static let catalog = URL(string: "https://mesu.apple.com/assets/macos/com_apple_macOSIPSW/com_apple_macOSIPSW.xml")!

    /// The newest restore image Apple's catalog lists for a virtual Mac (VirtualMac2,1): its
    /// version, build and URL from the catalog's Restore entry, and its size from the image's
    /// own Content-Length (a HEAD request: the catalog has none). Nil when the catalog or the
    /// image cannot be reached, or the catalog names no restore.
    static func newest() async -> MacOSRelease? {
        guard let (data, _) = try? await URLSession.shared.data(from: catalog),
              let plist = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil),
              let root = plist as? [String: Any],
              let byVersion = root["MobileDeviceSoftwareVersionsByVersion"] as? [String: Any],
              let first = byVersion["1"] as? [String: Any],
              let devices = first["MobileDeviceSoftwareVersions"] as? [String: Any],
              let virtualMac = devices["VirtualMac2,1"] as? [String: Any] else { return nil }
        // The catalog's builds, and the newest of them: Apple lists one now, but the version
        // decides, not the order the catalog happens to give them in.
        var latest: (version: String, build: String, url: URL)?
        for build in virtualMac.values.compactMap({ $0 as? [String: Any] }) {
            guard let restore = build["Restore"] as? [String: Any],
                  let version = restore["ProductVersion"] as? String, !version.isEmpty,
                  let number = restore["BuildVersion"] as? String, !number.isEmpty,
                  let link = restore["FirmwareURL"] as? String, let url = URL(string: link) else { continue }
            if let current = latest, current.version.localizedStandardCompare(version) != .orderedAscending { continue }
            latest = (version, number, url)
        }
        guard let found = latest else { return nil }
        // The size the image reports for itself: what the space check and the progress bar
        // read before any of it is downloaded.
        var head = URLRequest(url: found.url)
        head.httpMethod = "HEAD"
        guard let (_, response) = try? await URLSession.shared.data(for: head),
              let http = response as? HTTPURLResponse, http.statusCode == 200,
              http.expectedContentLength > 0 else { return nil }
        return MacOSRelease(id: found.build, name: name(forVersion: found.version), url: found.url,
                            bytes: http.expectedContentLength)
    }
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
        // macOS 27's iBootStage1 asserts usable RAM is at least 2 GB (patched by the engine for 2 GB).
        let leastRAM = Device.minimumRAMGB(forOS: release.name) * 1024
        let chosenRAM = max(ramMB, leastRAM)
        if chosenRAM > ramMB {
            HengeLog.log("install", "\(release.name) needs at least 2 GB to boot: the Mac is made with \(chosenRAM) MB instead of \(ramMB) MB")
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
                var mac = try prepare(name: name, ramMB: chosenRAM, rom: rom, diskGiB: diskGiB,
                                      identity: SoftwareIdentity.make())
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
                // A failed restore can leave the restore system running; stop it before its folder goes.
                if let made {
                    if henge_vm_state() == 1 { henge_vm_stop() }
                    for _ in 0..<50 where henge_vm_state() == 1 || henge_vm_state() == 3 {
                        try? await Task.sleep(nanoseconds: 100_000_000)
                    }
                    if henge_vm_state() != 1 && henge_vm_state() != 3 { try? FileManager.default.removeItem(at: made.directory) }
                }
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

    private func prepare(name: String, ramMB: Int, rom: URL, diskGiB: Int,
                         identity: SoftwareIdentity? = nil) throws -> VirtualMac {
        guard Self.supportedDiskGiB.contains(diskGiB) else { throw message("Unsupported disk size.") }
        let capacity = Int64(diskGiB) << 30
        // A new machine identity, as VZMacMachineIdentifier makes one: a random ECID.
        let ecid = UInt64.random(in: 1 << 40 ..< 1 << 62)
        var mac = VirtualMac(name: name, ecid: ecid, seed: 0, ramMB: ramMB, diskBytes: capacity)
        mac.softwareIdentity = identity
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
        var info: [String: Any] = ["name": name, "ecid": ecid, "seed": 0, "ramMB": ramMB]
        if let identity { info["softwareIdentity"] = identity.manifest }
        try JSONSerialization.data(withJSONObject: info).write(to: mac.directory.appendingPathComponent("machine.json"))
        HengeLog.log("install", "new machine \(name): ECID \(ecid), \(diskGiB) GiB sparse disk\(identity != nil ? ", a software identity" : "")")
        return mac
    }

    // MARK: The restore

    private func install(_ mac: VirtualMac, ipsw: URL, cpus: Int) async throws {
        guard JITBootstrap.ready else { throw message("Turn on JIT first: the installer runs the Mac's own restore system, which needs it.") }
        // The restore needs 2 GB, whatever the Mac is set to use afterwards, and gets at most 4 GB: the restore system
        // caches the ~15 GB it writes, so it fills all the memory it is given, and 10 GB of a 12 GB iPhone's RAM in use
        // (it is outside Henge's footprint, so iOS does not stop it) stalls the whole phone two thirds of the way through.
        // macOS 27's restore needs 4 GB even when the Mac itself is made with 2 GB (Device.minimumInstallRAMGB).
        var restoring = mac
        restoring.ramMB = min(max(mac.ramMB, Device.minimumInstallRAMGB(forOS: mac.osName) * 1024), 4096)
        let ram = GuestMemory.prepare(restoring)
        guard ram >= 2048 else { throw message("Installing needs a few more GB of free storage for the Mac's memory.") }
        HengeLog.log("install", "\(mac.name): restore system given \(ram) MB RAM (the Mac keeps \(mac.ramMB) MB)")
        setenv("HV_WRITE_CACHE", "0", 1) // the ~15 GB the restore writes goes straight to storage (host/disk.c); this process runs no other Mac
        EngineTuning.apply()
        EngineTuning.setTransCache(for: mac.id) // the install boot's translations warm this Mac's own cache
        guard SoftwareIdentity.prepare(mac.softwareIdentity) else { throw message("This Mac's software identity is invalid.") }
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

