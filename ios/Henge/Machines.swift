import Foundation
import UIKit

/// A Mac made on the Mac (HengeVM or Henge) and brought over: its boot ROM,
/// disk and auxiliary storage, and the identity it was installed with.
struct VirtualMac: Identifiable, Codable, Hashable {
    var id = UUID()
    var name: String
    var ecid: UInt64
    var seed: UInt64
    var ramMB: Int
    var diskBytes: Int64
    var added = Date()
    var osName: String?
    var lastUsed: Date?
    var soundEnabled: Bool?
    /// The size macOS is told its screen is. Macs made before this was a choice have none: 16:9.
    var screenWidth: Int?
    var screenHeight: Int?
    /// Use this device's native panel resolution and Retina density (iPad or iPhone).
    var retina: Bool?
    /// 16:9 at Retina density instead of the panel's shape: any device, and never together with `retina`.
    var retinaWide: Bool?
    /// About This Mac reports the device Henge runs on (its name and chip) instead of the
    /// virtual Mac. nil/false: the vmapple identity. Applied at the next boot.
    var reportHostIdentity: Bool?
    /// Reports this device unless a model was chosen. A Mac with neither a choice nor a model reports
    /// the device, which is the default.
    var reportsThisDevice: Bool { model == nil || reportHostIdentity == true }
    /// Write /product's display identity (the tall menu bar / Dynamic Island flags) for this
    /// Mac, where its tree carries the slots. nil: on, as before this switch. The resolution,
    /// the selected mode and the display page are untouched either way. Applied at the next boot.
    var displayIdentity: Bool?
    /// Whether the display identity is written: on unless this Mac turned it off.
    var writesDisplayIdentity: Bool { displayIdentity ?? true }
    /// The serial this Mac reports, chosen in its settings. nil: the one its machine identifier
    /// (ECID) derives. Set before the first start: macOS keeps its own copy of what it was
    /// installed with.
    var serial: String?
    /// The model identifier it reports ("Mac13,1"), chosen in its settings. nil: the ECID's own.
    var model: String?
    /// The board serial (MLB) it reports, changed in its settings. nil: the one its machine
    /// identifier derives.
    var boardSerial: String?
    /// The model number (the part number beside the model identifier), changed in its settings.
    /// nil: the one its machine identifier derives.
    var modelNumber: String?
    /// The UUID (IOPlatformUUID) it reports, changed in its settings. nil: the one its machine
    /// identifier derives.
    var uuid: String?
    /// The MAC address of its first Ethernet port (the ROM), changed in its settings. nil: the one
    /// its machine identifier derives.
    var macAddress: String?
    /// Apple Account compatibility (SoftwareIdentity): a macserial-coherent identity generated
    /// for this Mac at install. nil for ordinary Macs. Set once, never replaced; a Mac with one
    /// keeps the identity it was installed with, and saving/restoring RAM is unavailable.
    var softwareIdentity: SoftwareIdentity?
    /// Retina is the panel's own pixels at this device's shape, on an iPad or an iPhone, or a
    /// 16:9 screen at twice 1920 × 1080. Both are a choice now, on every device.
    var isRetina: Bool { retinaWide == true || (retina ?? false) }
    var screen: (width: Int, height: Int) {
        if retinaWide == true { return Device.retinaWidescreen }
        return isRetina ? Device.retinaScreen : (screenWidth ?? 1920, screenHeight ?? 1080)
    }
    /// What macOS is told the screen measures. (0, 0) leaves it to the resolution: no Retina mode.
    var displayMM: (width: Int, height: Int) {
        if retinaWide == true { return Device.retinaWidescreenMM }
        return isRetina ? Device.retinaMM : (0, 0)
    }
    var aspect: CGFloat { CGFloat(screen.width) / CGFloat(screen.height) }
    /// The screen's shape follows this device (Settings › Screen › Shape: This device), so
    /// its offered modes can turn with the host; a fixed 16:9 screen keeps its landscape shape.
    var followsDeviceShape: Bool {
        if retinaWide == true { return false }
        let s = screen
        return !((s.width == 1920 && s.height == 1080) ||
                 (s.width == Device.performanceWidescreen.width && s.height == Device.performanceWidescreen.height))
    }

    var directory: URL { Machines.directory(for: id) }
    var rom: URL { directory.appendingPathComponent("AVPBooter.vmapple2.bin") }
    var disk: URL { directory.appendingPathComponent("disk.img") }
    var aux: URL { directory.appendingPathComponent("auxiliary.bin") }
}

/// The two identity fields a Mac can be given: the serial it reports and its model identifier.
/// Both go through the engine at boot, which writes them into the guest's device tree.
enum MachineIdentity {
    /// One model the Mac can report: the identifier macOS reads as its model (`hw.model`) and the name
    /// the settings show beside it.
    struct Model: Identifiable {
        let identifier: String
        let name: String
        var id: String { identifier }
        var label: String { "\(name) (\(identifier))" }
    }

    /// The models the Mac can report: the three its machine identifier picks from, the M5
    /// laptops it can claim to be instead, and the M2-generation MacBooks below them.
    /// Each name is Apple's own for that model, measured from the real trees in the macOS
    /// restore image, and it is also the product-name the engine writes into the guest's
    /// tree -- at its full length, since the fixup grows the firmware's shorter slot.
    static let models = [
        Model(identifier: "Mac13,1", name: "Mac Studio"),
        Model(identifier: "Macmini9,1", name: "Mac mini"),
        Model(identifier: "iMac21,1", name: "iMac 24-inch"),
        Model(identifier: "Mac17,3", name: "MacBook Air (13-inch, M5)"),
        Model(identifier: "Mac17,4", name: "MacBook Air (15-inch, M5)"),
        Model(identifier: "Mac17,5", name: "MacBook Neo"),
        Model(identifier: "Mac17,13", name: "MacBook Pro 14-inch"),
        Model(identifier: "Mac14,2", name: "MacBook Air (M2, 2022)"),
        Model(identifier: "Mac14,15", name: "MacBook Air (15-inch, M2, 2023)"),
        Model(identifier: "Mac14,7", name: "MacBook Pro (13-inch, M2, 2022)"),
        Model(identifier: "Mac14,9", name: "MacBook Pro (14-inch, 2023)"),
        Model(identifier: "Mac14,5", name: "MacBook Pro (14-inch, 2023)"),
        Model(identifier: "Mac14,10", name: "MacBook Pro (16-inch, 2023)"),
        Model(identifier: "Mac14,6", name: "MacBook Pro (16-inch, 2023)"),
    ]

    /// Why a serial cannot be used, or nil if it can: 10 to 12 letters and digits, without I or O,
    /// the shape Apple's own serials have. Empty means the machine identifier's own.
    static func problem(_ serial: String) -> String? {
        let s = serial.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        if s.isEmpty { return nil }
        guard (10...12).contains(s.count) else { return "A serial has 10 to 12 characters." }
        guard s.allSatisfy({ $0.isASCII && ($0.isLetter || $0.isNumber) }) else {
            return "Use letters and digits only."
        }
        guard !s.contains("I"), !s.contains("O") else { return "Apple's serials have no I or O in them." }
        return nil
    }

    /// A new serial in Apple's shape: ten characters from the alphabet without I or O.
    static func randomSerial() -> String {
        let alphabet = Array("0123456789ABCDEFGHJKLMNPQRSTUVWXYZ")
        return String((0..<10).map { _ in alphabet.randomElement()! })
    }

    /// The name macOS shows for a model the picker offers. About This Mac's title comes from
    /// the tree's product-name; changing only the identifier left it saying the old Mac's name.
    static func productName(for model: String?) -> String? {
        model.flatMap { chosen in models.first { $0.identifier == chosen }?.name }
    }

    /// The identity a Mac's settings show: what its guest reports at its next boot — the changes
    /// below, or the identity its machine identifier makes (the software identity's when one is
    /// stored: its serial, board serial and MAC, and Macmini8,1). The model picked in About This
    /// Mac (when it is not the device's own) names the model identifier, product name and the
    /// profile's part number, so the fields follow the picker.
    struct Generated {
        var serial, boardSerial, modelNumber, uuid, mac: String
    }

    static func generated(_ mac: VirtualMac) -> Generated {
        identity(ecid: mac.ecid, software: mac.softwareIdentity, model: pickedModel(mac))
    }

    /// The identity a fresh machine identifier makes for the fields' "Generate New Serials":
    /// the serial, board serial, model number, UUID and MAC of a new ECID (a random seed), for
    /// the model the Mac reports. The same seed makes the same identity, so a new serial typed
    /// in by hand is not regenerated behind the user's back. The generated-identity call, not
    /// the settings one: that reads the identity the last boot applied, so a Generate drew the
    /// Mac's old values back (and mixed them with the seed's) instead of a new identity.
    static func fresh(_ mac: VirtualMac, seed: UInt64) -> Generated {
        var serialText = [CChar](repeating: 0, count: 13), mlbText = [CChar](repeating: 0, count: 18)
        var modelNumberText = [CChar](repeating: 0, count: 12), uuidText = [CChar](repeating: 0, count: 37)
        var macText = [CChar](repeating: 0, count: 18)
        henge_vm_generated_identity(seed, pickedModel(mac).flatMap { $0 }, &serialText, &mlbText,
                                    &modelNumberText, &uuidText, &macText)
        return Generated(serial: String(cString: serialText), boardSerial: String(cString: mlbText),
                         modelNumber: String(cString: modelNumberText), uuid: String(cString: uuidText),
                         mac: String(cString: macText))
    }

    /// The model the guest's identity follows from the model picker, or nil for the device's own
    /// (reportThisDevice / no model chosen).
    static func pickedModel(_ mac: VirtualMac) -> String? {
        mac.reportHostIdentity == true ? nil : mac.model
    }

    private static func identity(ecid: UInt64, software: SoftwareIdentity?, model: String?) -> Generated {
        var serialText = [CChar](repeating: 0, count: 13), mlbText = [CChar](repeating: 0, count: 18)
        var modelNumberText = [CChar](repeating: 0, count: 12), uuidText = [CChar](repeating: 0, count: 37)
        var macText = [CChar](repeating: 0, count: 18)
        henge_vm_machine_identity(ecid, software?.serial, software?.mlb, software?.mac,
                                  model.flatMap { $0 }, &serialText, &mlbText, &modelNumberText,
                                  &uuidText, &macText)
        return Generated(serial: String(cString: serialText), boardSerial: String(cString: mlbText),
                         modelNumber: String(cString: modelNumberText), uuid: String(cString: uuidText),
                         mac: String(cString: macText))
    }

    /// Hands the choice to the engine. Call before henge_vm_boot or henge_vm_resume.
    static func apply(_ mac: VirtualMac) {
        let serial = mac.serial?.trimmingCharacters(in: .whitespacesAndNewlines).uppercased() ?? ""
        let usable = problem(serial) == nil && !serial.isEmpty
        henge_vm_set_machine_identity(usable ? serial : nil, mac.boardSerial, mac.modelNumber, mac.uuid,
                                       mac.macAddress, mac.model, productName(for: mac.model))
        henge_vm_set_display_identity(mac.writesDisplayIdentity ? 1 : 0)
    }
}

/// How much RAM a Mac gets. The engine first asks the kernel to leave it out of Henge's footprint,
/// which is allowed once a debugger has attached (how JIT is turned on). If that is refused it uses
/// a file beside the disk: iOS's memory limit does not count a mapped file's pages either.
enum GuestMemory {
    /// Points the engine at the file (it is unlinked as soon as it is open) and returns the size that fits.
    static func prepare(_ mac: VirtualMac) -> UInt64 {
        let file = mac.directory.appendingPathComponent("ram.tmp")
        setenv("HV_RAM_FILE", file.path, 1)
        let free = (try? mac.directory.resourceValues(forKeys: [.volumeAvailableCapacityForImportantUsageKey]))?
            .volumeAvailableCapacityForImportantUsage ?? 0
        let room = free > 0 ? UInt64(max(free - (2 << 30), 0)) >> 20 : UInt64.max
        // The blocks held for a Mac app's large reservations (henge-ios-jit.c) sit in 60 of the 64 GB the high space
        // offers, leaving the rest in pieces too small to measure, so every device looked like it had no room for a
        // Mac (#221). They are given back when QEMU starts in any case; this gives them back before the measurement.
        henge_ios_release_high_room()
        let reach = henge_largest_mapping_mb()
        // macOS 27's iBootStage1 asserts usable RAM is at least 2 GB (patched for its 2048 MB case): give it at least 2 GB.
        let least = Device.minimumRAMGB(forOS: mac.osName) * 1024
        let asked = max(mac.ramMB, least)
        if asked > mac.ramMB {
            HengeLog.log("session", "\(mac.osName ?? "macOS 27") needs at least 2 GB to boot: guest RAM raised from \(mac.ramMB) MB to \(asked) MB")
        }
        let ram = min(UInt64(asked), room, reach > 512 ? reach - 512 : 0) / 512 * 512
        HengeLog.log("session", "guest RAM \(ram) MB (asked \(mac.ramMB), disk room \(room), largest mapping \(reach))")
        return ram
    }
}

/// machine.json in an exported folder (tools/export_ios.sh writes it).
private struct MachineFile: Codable {
    var name: String?
    var ecid: UInt64
    var seed: UInt64?
    var ramMB: Int?
    var soundEnabled: Bool?
    var softwareIdentity: SoftwareIdentity?
}

@MainActor
final class Machines: ObservableObject {
    static let shared = Machines()

    @Published private(set) var all: [VirtualMac] = []
    @Published private(set) var importing: String?
    @Published var lastError: String?
    /// Each Mac's disk usage as last measured. `VirtualMac.bytesUsed` stats the disk image,
    /// and the pages read the figure while rendering — the Home page's Disk tile would run
    /// that stat on every render of the page. Refreshed when the list changes and when the
    /// app returns to the foreground (`collectImports`); a Mac measured before is answered
    /// from here, one measured never from the disk directly.
    @Published private(set) var diskUsage: [UUID: Int64] = [:]

    func bytesUsed(for mac: VirtualMac) -> Int64 { diskUsage[mac.id] ?? mac.bytesUsed }

    private func measureDiskUsage() {
        var usage: [UUID: Int64] = [:]
        for mac in all { usage[mac.id] = mac.bytesUsed }
        guard usage != diskUsage else { return }
        diskUsage = usage
    }

    /// The files an exported machine folder holds; its disk is disk.img, or disk.img.hvsparse (tools/export_ios.sh packs it).
    static let required = ["AVPBooter.vmapple2.bin", "auxiliary.bin", "machine.json"]
    static let packedDisk = "disk.img.hvsparse"

    nonisolated static func hasDisk(_ folder: URL) -> Bool {
        let fm = FileManager.default
        return fm.fileExists(atPath: folder.appendingPathComponent("disk.img").path)
            || fm.fileExists(atPath: folder.appendingPathComponent(packedDisk).path)
    }

    @Published private(set) var unpacked: Double = 0
    /// While a Mac is being exported: its name and how far along.
    @Published private(set) var exporting: String?
    @Published private(set) var exported: Double = 0
    /// Written; being read back.
    @Published private(set) var checking = false
    @Published private(set) var lastExportBytes: Int64 = 0
    /// The last finished export, ready to be moved out of Henge.
    @Published var lastExport: URL?

    private init() {
        load()
        removeLeftovers()
    }

    /// The file the installer puts in a machine's folder once macOS is on its disk (it holds the release's name).
    nonisolated static let installedMarker = "installed"

    /// Machine folders nothing refers to (an install cut short by a crash or by quitting): their disks take real space.
    /// A folder whose install finished (Henge stopped before it was listed) is listed again instead, and nothing is
    /// removed when the list itself could not be read: every Mac would look unreferenced.
    /// Downloads by builds before 0.3 kept a stopped download in the system's temporary files, where nothing could resume
    /// or delete it (#58): those go. Downloads now stay in Restore images as .part files and go on from there.
    private func removeOldTemporaryDownloads() {
        let tmp = URL(fileURLWithPath: NSTemporaryDirectory())
        guard let names = try? FileManager.default.contentsOfDirectory(atPath: tmp.path) else { return }
        for name in names where name.hasPrefix("CFNetworkDownload_") && name.hasSuffix(".tmp") {
            try? FileManager.default.removeItem(at: tmp.appendingPathComponent(name))
        }
    }

    private func removeLeftovers() {
        removeOldTemporaryDownloads()
        if listUnreadable {
            HengeLog.log("machines", "the list of Macs could not be read: no machine folder is removed")
            return
        }
        let known = Set(all.map(\.id))
        let fm = FileManager.default
        let items = (try? fm.contentsOfDirectory(at: Self.root, includingPropertiesForKeys: nil)) ?? []
        for item in items {
            guard let id = UUID(uuidString: item.lastPathComponent), !known.contains(id) else { continue }
            let marker = item.appendingPathComponent(Self.installedMarker)
            if fm.fileExists(atPath: marker.path), let data = try? Data(contentsOf: item.appendingPathComponent("machine.json")),
               let info = try? JSONDecoder().decode(MachineFile.self, from: data),
               fm.fileExists(atPath: item.appendingPathComponent("disk.img").path) {
                let diskBytes = (try? fm.attributesOfItem(atPath: item.appendingPathComponent("disk.img").path)[.size] as? NSNumber)?.int64Value ?? 0
                var mac = VirtualMac(id: id, name: info.name ?? "Mac", ecid: info.ecid, seed: info.seed ?? 0,
                                     ramMB: info.ramMB ?? Device.suggestedRAMGB * 1024, diskBytes: diskBytes)
                guard info.softwareIdentity?.isValid != false else { continue } // a damaged identity is not listed
                mac.softwareIdentity = info.softwareIdentity
                let os = (try? String(contentsOf: marker, encoding: .utf8))?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
                mac.osName = os.isEmpty ? nil : os
                (mac.screenWidth, mac.screenHeight) = Device.fittingScreen
                all.append(mac)
                save()
                try? fm.removeItem(at: item.appendingPathComponent("restore"))
                HengeLog.log("machines", "\(mac.name) finished installing but was not listed: listed again")
                continue
            }
            HengeLog.log("machines", "removing the unfinished machine \(id)")
            try? fm.removeItem(at: item)
        }
    }

    nonisolated static var root: URL {
        let base = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        return base.appendingPathComponent("Machines", isDirectory: true)
    }
    nonisolated static func directory(for id: UUID) -> URL { root.appendingPathComponent(id.uuidString, isDirectory: true) }
    /// Where Finder file sharing puts what the user drops on Henge.
    nonisolated static var inbox: URL { FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0] }

    /// Folders dropped into Henge's Documents over Finder (or the Files app) that look like
    /// an exported machine are moved in. A move, not a copy: a disk image is tens of gigabytes.
    func collectImports() {
        Task { await collect() }
    }

    private func collect() async {
        guard importing == nil, let items = try? FileManager.default.contentsOfDirectory(at: Self.inbox, includingPropertiesForKeys: nil) else { return }
        for folder in items where Self.hasDisk(folder) && Self.required.allSatisfy({ FileManager.default.fileExists(atPath: folder.appendingPathComponent($0).path) }) {
            await adopt(folder, move: true)
        }
        measureDiskUsage()
    }

    /// A folder chosen in the Files picker: copied (it may be on another volume).
    func importFolder(_ folder: URL) {
        Task {
            let scoped = folder.startAccessingSecurityScopedResource()
            defer { if scoped { folder.stopAccessingSecurityScopedResource() } }
            await adopt(folder, move: false)
        }
    }

    private func adopt(_ folder: URL, move: Bool) async {
        do {
            let data = try Data(contentsOf: folder.appendingPathComponent("machine.json"))
            let info = try JSONDecoder().decode(MachineFile.self, from: data)
            guard info.softwareIdentity?.isValid != false else { throw message("This Mac's software identity is invalid.") }
            if let identity = info.softwareIdentity, all.contains(where: { $0.softwareIdentity?.id == identity.id }) {
                throw message("A Mac with this software identity is already listed. Use that Mac, or create a new Mac.")
            }
            let missing = Self.required.filter { !FileManager.default.fileExists(atPath: folder.appendingPathComponent($0).path) }
            guard missing.isEmpty, Self.hasDisk(folder) else { throw message("The folder is missing \((missing + (Self.hasDisk(folder) ? [] : ["disk.img"])).joined(separator: ", ")).") }
            var mac = VirtualMac(name: info.name ?? folder.lastPathComponent, ecid: info.ecid, seed: info.seed ?? 0,
                                 ramMB: info.ramMB ?? 2048, diskBytes: 0, soundEnabled: info.soundEnabled)
            mac.softwareIdentity = info.softwareIdentity
            importing = mac.name
            unpacked = 0
            let dest = mac.directory
            let fm = FileManager.default
            try fm.createDirectory(at: dest, withIntermediateDirectories: true)
            excludeFromBackup()
            for name in ["AVPBooter.vmapple2.bin", "auxiliary.bin", "machine.json", "disk.img"] {
                let from = folder.appendingPathComponent(name)
                guard fm.fileExists(atPath: from.path) else { continue }
                if move { try fm.moveItem(at: from, to: dest.appendingPathComponent(name)) }
                else { try fm.copyItem(at: from, to: dest.appendingPathComponent(name)) }
            }
            let packed = folder.appendingPathComponent(Self.packedDisk)
            if fm.fileExists(atPath: packed.path) {
                // Off the main thread: unpacking tens of gigabytes takes minutes.
                let target = mac.disk.path, source = packed.path
                let ok = await Task.detached { () -> Bool in
                    hv_sparse_unpack(source, target, { done, total, _ in
                        let fraction = Double(done) / Double(max(total, 1))
                        Task { @MainActor in Machines.shared.unpacked = fraction }
                    }, nil) == 0
                }.value
                guard ok else {
                // A moved folder's own files go back: they were the backup.
                if move {
                    for name in ["AVPBooter.vmapple2.bin", "auxiliary.bin", "machine.json", "Image", "initrd.img"] {
                        try? fm.moveItem(at: dest.appendingPathComponent(name), to: folder.appendingPathComponent(name))
                    }
                }
                try? fm.removeItem(at: dest)
                throw message("The packed disk could not be unpacked (not enough space, or a damaged backup).")
            }
                if move { try? fm.removeItem(at: packed) }
            }
            if move { try? fm.removeItem(at: folder) }
            mac.diskBytes = (try? fm.attributesOfItem(atPath: mac.disk.path)[.size] as? Int64) ?? 0
            all.append(mac)
            save()
            measureDiskUsage()
            HengeLog.log("machines", "imported \(mac.name) (ECID \(mac.ecid), \(mac.diskBytes >> 30) GB disk)")
        } catch {
            lastError = error.localizedDescription
            HengeLog.log("machines", "import of \(folder.lastPathComponent) failed: \(error.localizedDescription)")
        }
        importing = nil
    }

    /// What macOS's disk can be made to hold, for a Mac that has `bytes` now.
    nonisolated static func biggerDisks(than bytes: Int64) -> [Int] { [64, 128, 256, 512].filter { Int64($0) << 30 > bytes + (8 << 30) } }

    /// A bigger disk for a Mac that is shut down, its files kept (hv_disk_grow). It takes no space until macOS uses it.
    @Published private(set) var growing: String?
    func grow(_ mac: VirtualMac, toGB gb: Int, done: @escaping (VirtualMac?) -> Void) {
        guard growing == nil, exporting == nil, importing == nil else { return }
        guard [0, 2].contains(henge_vm_state()) else { lastError = "Shut the Mac down first."; return done(nil) }
        growing = mac.name
        lastError = nil
        Task {
            InstantResume.discard(for: mac) // a saved Mac belongs to the disk as it was
            let path = mac.disk.path
            let problem = await Task.detached { () -> String? in
                var err = [CChar](repeating: 0, count: 256)
                return hv_disk_grow(path, UInt64(gb) << 30, &err, 256) == 0 ? nil : String(cString: err)
            }.value
            growing = nil
            if let problem {
                lastError = "\(mac.name)'s disk was not made bigger. \(problem)"
                HengeLog.log("machines", "growing \(mac.name) to \(gb) GB failed: \(problem)")
                return done(nil)
            }
            var bigger = mac
            bigger.diskBytes = Int64(gb) << 30
            update(bigger)
            HengeLog.log("machines", "\(mac.name)'s disk is \(gb) GB now")
            done(bigger)
        }
    }

    /// Clears the failed-boot record in a shut-down Mac's NVRAM (hv_aux_clear_boot_failure): iBoot
    /// keeps the failed boots there and, after several, offers to reinstall macOS instead of booting
    /// it. Everything else in the Mac's NVRAM stays. `done` says whether a record was cleared.
    func clearFailedBoots(_ mac: VirtualMac, done: @escaping (Bool) -> Void) {
        guard growing == nil, exporting == nil, importing == nil else { return }
        guard [0, 2].contains(henge_vm_state()) else { lastError = "Shut the Mac down first."; return done(false) }
        lastError = nil
        Task {
            // A saved Mac resumes with the NVRAM it had: it would write the record back.
            InstantResume.discard(for: mac)
            let path = mac.aux.path
            let problem = await Task.detached { () -> String? in
                var err = [CChar](repeating: 0, count: 256)
                return hv_aux_clear_boot_failure(path, &err, 256) == 0 ? nil : String(cString: err)
            }.value
            if let problem {
                lastError = problem
                HengeLog.log("machines", "clearing \(mac.name)'s failed boot failed: \(problem)")
                return done(false)
            }
            HengeLog.log("machines", "cleared \(mac.name)'s failed-boot record")
            done(true)
        }
    }

    /// Makes a folder "Bring in a Mac" can read back (the same files tools/export_ios.sh writes),
    /// in Documents/Exports, which the Files app can reach. Deleting Henge deletes that folder too,
    /// so it has to be moved out of Henge before a reinstall that replaces the app's data.
    func export(_ mac: VirtualMac) {
        guard exporting == nil, importing == nil, growing == nil else { return }
        guard [0, 2].contains(henge_vm_state()) else { lastError = "Shut the Mac down first."; return } // a disk in use is not one moment's
        exporting = mac.name
        checking = false
        exported = 0
        lastExport = nil
        lastError = nil
        UIApplication.shared.isIdleTimerDisabled = true // a locked screen would suspend the app mid-way
        Task {
            defer {
                exporting = nil
                UIApplication.shared.isIdleTimerDisabled = false
            }
            do { lastExport = try await writeExport(mac) } catch {
                lastError = error.localizedDescription
                HengeLog.log("machines", "export of \(mac.name) failed: \(error.localizedDescription)")
            }
        }
    }

    private func writeExport(_ mac: VirtualMac) async throws -> URL {
        let fm = FileManager.default
        let exports = Self.inbox.appendingPathComponent("Exports", isDirectory: true)
        let safeName = mac.name.replacingOccurrences(of: "/", with: "-")
        let final = exports.appendingPathComponent(safeName, isDirectory: true)
        // Not under its final name until it is whole, so a cut-short export can't be mistaken for a Mac.
        let partial = exports.appendingPathComponent(safeName + ".partial", isDirectory: true)
        try? fm.removeItem(at: partial)
        let used = (try? mac.disk.resourceValues(forKeys: [.totalFileAllocatedSizeKey]))?.totalFileAllocatedSize ?? 0
        let free = (try? Self.root.resourceValues(forKeys: [.volumeAvailableCapacityForImportantUsageKey]))?.volumeAvailableCapacityForImportantUsage ?? 0
        let needed = Int64(used) + (256 << 20)
        if free > 0 && free < needed {
            throw message("Backing up \(mac.name) needs up to \(ByteText.string(UInt64(needed))) free; this \(Device.name) has \(ByteText.string(UInt64(free))). Deleting a downloaded macOS installer (Install macOS, swipe it) frees about 16 GB.")
        }
        try fm.createDirectory(at: partial, withIntermediateDirectories: true)
        do {
            try fm.copyItem(at: mac.rom, to: partial.appendingPathComponent("AVPBooter.vmapple2.bin"))
            try fm.copyItem(at: mac.aux, to: partial.appendingPathComponent("auxiliary.bin"))
            var info: [String: Any] = ["name": mac.name, "ecid": mac.ecid, "seed": mac.seed, "ramMB": mac.ramMB, "soundEnabled": mac.soundEnabled ?? true]
            if let identity = mac.softwareIdentity { info["softwareIdentity"] = identity.manifest }
            try JSONSerialization.data(withJSONObject: info).write(to: partial.appendingPathComponent("machine.json"))
            let source = mac.disk.path, target = partial.appendingPathComponent(Self.packedDisk).path
            let ok = await Task.detached { () -> Bool in
                hv_sparse_pack_compressed(source, target, { done, total, _ in
                    let fraction = Double(done) / Double(max(total, 1))
                    Task { @MainActor in Machines.shared.exported = fraction }
                }, nil) == 0
            }.value
            guard ok else { throw message("The disk could not be written (not enough space?).") }
            // Read back and checked before it is called a backup.
            exported = 0
            checking = true
            let whole = await Task.detached { () -> Bool in
                hv_sparse_verify(target, { done, total, _ in
                    let fraction = Double(done) / Double(max(total, 1))
                    Task { @MainActor in Machines.shared.exported = fraction }
                }, nil) == 0
            }.value
            guard whole else { throw message("The backup did not read back as it was written, so it was not kept.") }
            let size = (try? fm.attributesOfItem(atPath: target)[.size] as? Int64) ?? 0
            lastExportBytes = size
            HengeLog.log("machines", "backup: \(ByteText.string(UInt64(used))) packed to \(ByteText.string(UInt64(max(size, 0))))")
            try? fm.removeItem(at: final) // the one before, only now that the new one is whole
            try fm.moveItem(at: partial, to: final)
        } catch {
            try? fm.removeItem(at: partial)
            throw error
        }
        HengeLog.log("machines", "exported \(mac.name) to \(final.path)")
        return final
    }

    /// A machine made here (the installer), already in its directory.
    func add(_ mac: VirtualMac) {
        all.removeAll { $0.id == mac.id }
        all.append(mac)
        save()
        measureDiskUsage()
    }

    func update(_ mac: VirtualMac) {
        guard let i = all.firstIndex(where: { $0.id == mac.id }) else { return }
        all[i] = mac
        save()
    }

    func delete(_ id: UUID) {
        try? FileManager.default.removeItem(at: Self.directory(for: id))
        // Its translation cache too (EngineTuning.setTransCache): two files in Documents/caches.
        let caches = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
            .appendingPathComponent("caches", isDirectory: true)
        try? FileManager.default.removeItem(at: caches.appendingPathComponent(id.uuidString + ".cache"))
        try? FileManager.default.removeItem(at: caches.appendingPathComponent(id.uuidString + ".cache.spill"))
        all.removeAll { $0.id == id }
        save()
        measureDiskUsage()
    }

    private var listURL: URL { Self.root.appendingPathComponent("machines.json") }

    /// Disk images are tens of gigabytes: keep them out of iCloud and computer backups.
    private func excludeFromBackup() { Self.excludeFromBackup(Self.root) }

    nonisolated static func excludeFromBackup(_ dir: URL) {
        var url = dir
        var values = URLResourceValues()
        values.isExcludedFromBackup = true
        try? url.setResourceValues(values)
    }

    /// machines.json is there but did not decode (damaged, or written by a newer Henge).
    private var listUnreadable = false

    private func load() {
        guard let data = try? Data(contentsOf: listURL) else { return }
        guard let list = try? JSONDecoder().decode([VirtualMac].self, from: data) else {
            listUnreadable = true
            HengeLog.log("machines", "machines.json (\(data.count) bytes) could not be read")
            return
        }
        all = list.filter { FileManager.default.fileExists(atPath: $0.disk.path) }
        measureDiskUsage()
    }

    private func save() {
        try? FileManager.default.createDirectory(at: Self.root, withIntermediateDirectories: true)
        excludeFromBackup()
        if let data = try? JSONEncoder().encode(all) { try? data.write(to: listURL, options: .atomic) }
    }

    private func message(_ text: String) -> NSError {
        NSError(domain: "Henge", code: 1, userInfo: [NSLocalizedDescriptionKey: text])
    }
}
