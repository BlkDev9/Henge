import SwiftUI
import UniformTypeIdentifiers

/// Download macOS (or use a copy already on this device) and install it on a new Mac.
struct InstallView: View {
    /// Whether this tab is the one on: its title blurs in and out as tabs change.
    var active: Bool = true
    /// Bumped when the Install pill is pressed while this tab is on: the page scrolls up to
    /// its title, as pressing a tab does in iOS.
    var popToken: Int = 0
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @ObservedObject private var installer = Installer.shared
    @ObservedObject private var jit = JITCoordinator.shared
    @State private var jitReady = JITBootstrap.ready
    @StateObject private var display = DisplayRouter()
    @State private var release = MacOSRelease.all.first(where: Installer.haveImage) ?? MacOSRelease.recommended
    @State private var name = "Mac"
    @State private var ramGB = Device.suggestedRAMGB
    @State private var diskGiB = Installer.defaultDiskGiB
    @State private var deleteAfter = false
    @State private var softwareCompatibility = false
    @State private var refresh = 0 // redraws the list when a download is deleted
    @State private var details = false
    @State private var stageStarted = Date()
    @State private var stageSeen = -1
    @State private var confirmDeleteDownload: MacOSRelease?
    /// The figure's symbol under a finger: it lifts and holds while the finger is down
    /// (the pill icons' press, on a symbol that does no work), and the lift's end plays
    /// its bounce. Aesthetic only.
    @State private var symbolDown = false
    @State private var symbolLifts = 0
    /// Apple's newest restore image, from its catalog (mesu.apple.com): the list ends with
    /// it when it is not one of the builds already listed.
    @State private var latestRelease: MacOSRelease?
    @State private var importingIPSW = false
    @State private var importError: String?
    @State private var importedRelease: MacOSRelease?
    @AppStorage("henge.imported.ipsw.name") private var importedName: String = ""
    @AppStorage("henge.cpus") private var cpus = 3 // see MacSettingsView: 3 keeps the host a core

    var body: some View {
        NavigationStack {
            ScrollViewReader { proxy in
                ScrollView {
                    VStack(spacing: 0) {
                        // The title lives in the content, as the home page's does, with the same
                        // empty bar above it, so it starts at the same height on every page.
                        DeskTitle(installer.busy ? "Installing" : "Create a new Mac")
                            .deskTitleBlur(active: active)
                        // Each card settles into its place as the one before gives
                        // way: pressing Install fades the choosing card out and settles
                        // the install screen — with its steps — into place, a fade with a
                        // small scale, instead of the page cutting over in one frame.
                        // The steps card is part of the screen, so it settles with it.
                        // An ease, not the shared spring: the spring's bounce carries
                        // the scale past the card's own size, and the page clips the
                        // overshoot — the same cut the slide gave, for a moment.
                        Group {
                            switch installer.phase {
                            case .idle:
                                chooser
                                    .transition(reduceMotion ? .opacity : .deskRise)
                            case .checking:
                                ProgressView("Preparing to install macOS…")
                                    .padding(20)
                                    .transition(reduceMotion ? .opacity : .deskRise)
                            case .downloading, .preparing, .installing:
                                progress
                                    .transition(reduceMotion ? .opacity : .deskRise)
                            case .done(let text):
                                finished(text)
                                    .transition(reduceMotion ? .opacity : .deskRise)
                            case .failed(let text):
                                failed(text)
                                    .transition(reduceMotion ? .opacity : .deskRise)
                            }
                        }
                        .animation(reduceMotion ? nil : DeskMotion.glide, value: installer.phase)
                    }
                    .padding(.horizontal, 16)
                    .padding(.top, Desk.pageTop) // the same title height as Home and Settings
                    .padding(.bottom, 24)
                    .deskColumn()
                    // The page's own top, padding and all: scrolled to it, the title is back
                    // under the pill at the height every page starts at.
                    .id(Self.top)
                }
                .background(Desk.page)
                // The same empty bar the home page keeps above its title: this is what puts
                // every page's title at the same height below the tab pill.
                .deskBarless()
                .onChange(of: popToken) { _ in
                    // The pill of the page already on: up to the page's title.
                    withAnimation(reduceMotion ? nil : DeskMotion.panel) {
                        proxy.scrollTo(Self.top, anchor: .top)
                    }
                }
                .onAppear { loadImported() }
                // Apple's newest version, listed without anyone asking for it: the catalog
                // names only the newest it publishes, and a failure leaves the list as it is.
                .task { latestRelease = await MacOSRelease.newest() }
                .task {
                    while !Task.isCancelled { // the region may be claimed after a hand-off to StikDebug
                        jitReady = JITBootstrap.ready
                        try? await Task.sleep(nanoseconds: 1_000_000_000)
                    }
                }
                .fileImporter(isPresented: $importingIPSW, allowedContentTypes: [UTType(filenameExtension: "ipsw") ?? .data]) { result in
                    guard case let .success(url) = result else { return }
                    // The copy is made and checked off the main actor: an image is 12-25 GB, and a
                    // Files provider may still have to fetch it. A file that fails the check is
                    // never offered for install, rather than failing the restore minutes later.
                    Task {
                        do {
                            let imported = try await MacOSRelease.imported(url: url)
                            importedRelease = imported
                            importedName = imported.name
                            release = imported
                            refresh += 1
                        } catch {
                            importError = error.localizedDescription
                            HengeLog.log("install", "import failed: \(error.localizedDescription)")
                        }
                    }
                }
                .alert("That file could not be used", isPresented: Binding(get: { importError != nil }, set: { if !$0 { importError = nil } })) {
                    Button("OK", role: .cancel) {}
                } message: {
                    Text(importError ?? "")
                }
            }
        }
    }

    /// The page's own top, for the scroll the Install pill asks for.
    private static let top = "install top"

    private func loadImported() {
        guard !importedName.isEmpty else { return }
        let url = Installer.imageDirectory.appendingPathComponent("imported.ipsw")
        guard FileManager.default.fileExists(atPath: url.path) else { return }
        let size = (try? url.resourceValues(forKeys: [.fileSizeKey]))?.fileSize ?? 0
        // The name is read from the image itself again: an image imported before the name came
        // from there keeps the name it was given until its manifest can be read.
        let name = MacOSRelease.importedName(url) ?? importedName
        importedName = name
        let r = MacOSRelease(id: "imported", name: name, url: url, bytes: Int64(size))
        importedRelease = r
        if release.id != r.id && !releases.contains(where: { $0.id == release.id }) { release = r }
        if !release.supportsSoftwareCompatibility { softwareCompatibility = false }
    }

    // MARK: Choosing

    /// The versions listed: the builds in the app, then Apple's newest from its catalog when
    /// it is not one of them (a build already known, or the same version, is not listed
    /// twice). Oldest first, as the list is read.
    private var releases: [MacOSRelease] {
        guard let latest = latestRelease,
              !MacOSRelease.all.contains(where: { $0.id == latest.id || $0.name == latest.name }) else {
            return MacOSRelease.all
        }
        return MacOSRelease.all + [latest]
    }

    @ViewBuilder private var chooser: some View {
        DeskHeading("Version", symbol: "arrow.down.circle")
        VStack(spacing: 0) {
            ForEach(releases) { r in
                HStack(spacing: 0) {
                    Button { release = r } label: { versionRow(r) }
                        .buttonStyle(.plain)
                    deleteButton(r)
                }
                    .contextMenu {
                        if Installer.haveImage(r) || Installer.partSize(r) != nil {
                            Button("Delete Download", role: .destructive) { confirmDeleteDownload = r }
                        }
                    }
                if r.id != releases.last?.id { Rectangle().fill(Desk.hairline).frame(height: 0.5) }
            }
            if let imported = importedRelease {
                Rectangle().fill(Desk.hairline).frame(height: 0.5)
                HStack(spacing: 0) {
                    Button { release = imported } label: { versionRow(imported) }
                        .buttonStyle(.plain)
                    deleteButton(imported)
                }
                    .contextMenu {
                        if Installer.haveImage(imported) || Installer.partSize(imported) != nil {
                            Button("Delete Image", role: .destructive) { confirmDeleteDownload = imported }
                        }
                    }
            }
        }
        .deskCard()
        .id(refresh)
        .confirmationDialog(confirmDeleteDownload?.id == "imported" ? "Delete the imported image?" : "Delete this download?",
                            isPresented: Binding(get: { confirmDeleteDownload != nil }, set: { if !$0 { confirmDeleteDownload = nil } }),
                            titleVisibility: .visible) {
            Button(confirmDeleteDownload?.id == "imported" ? "Delete Image" : "Delete Download", role: .destructive) {
                if let r = confirmDeleteDownload {
                    Installer.deleteImage(r)
                    if r.id == "imported" {
                        // The imported image is gone from storage: its row goes, and the selection
                        // goes back to a release that can be downloaded again — the file the
                        // selection would download from was the pick, which is not here to read.
                        importedRelease = nil
                        importedName = ""
                        if release.id == r.id { release = MacOSRelease.recommended }
                    }
                }
                refresh += 1
            }
        }

        Button("Import an IPSW file…") { importingIPSW = true }
            .font(.system(size: 15, weight: .semibold))
            .foregroundStyle(Desk.accentLight)
            .padding(.top, 8)
            .padding(.bottom, 4)

        DeskHeading("New Mac", symbol: "plus.circle")
        VStack(spacing: 0) {
            TextField("Name", text: $name)
                .font(.system(size: 16))
                .padding(.horizontal, 17)
                .padding(.vertical, 14)
            Rectangle().fill(Desk.hairline).frame(height: 0.5)
            Stepper(value: $ramGB, in: Device.memoryChoices) {
                HStack {
                    Text("Memory").font(.system(size: 16))
                    Spacer()
                    Text("\(ramGB) GB").font(.system(size: 16, weight: .semibold))
                }
            }
            .padding(.horizontal, 17)
            .padding(.vertical, 10)
            if let note = Device.memoryNote(ramGB) {
                Text(note)
                    .font(.system(size: 13))
                    .foregroundStyle(Desk.dim)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(.horizontal, 17)
                    .padding(.bottom, 10)
            }
            Rectangle().fill(Desk.hairline).frame(height: 0.5)
            Picker("Disk size", selection: $diskGiB) {
                ForEach(Installer.supportedDiskGiB, id: \.self) { size in
                    Text("\(size) GiB").tag(size)
                }
            }
            .pickerStyle(.segmented)
            .font(.system(size: 16))
            .padding(.horizontal, 17)
            .padding(.vertical, 10)
            Text("Choose the disk size for this new Mac. Storage is used as the disk fills up. The size cannot be changed here after installation.")
                .font(.system(size: 13))
                .foregroundStyle(Desk.dim)
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(.horizontal, 17)
                .padding(.bottom, 10)
            Rectangle().fill(Desk.hairline).frame(height: 0.5)
            if release.supportsSoftwareCompatibility {
                Toggle("Apple Account compatibility (experimental)", isOn: $softwareCompatibility)
                    .font(.system(size: 16))
                    .padding(.horizontal, 17).padding(.vertical, 10)
                if softwareCompatibility {
                    Text("Creates this Mac's own macserial-style software identity for Apple's account, activation and cloud services, and changes what macOS sees it as (a Mac mini (2018)). Needs a new Mac: an installed one keeps the identity it has. iMessage and FaceTime are not supported yet, and Instant Resume is unavailable for this Mac — closing Henge means a cold boot.")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(.horizontal, 17).padding(.bottom, 10)
                }
                Rectangle().fill(Desk.hairline).frame(height: 0.5)
            }
            Toggle("Delete the download after", isOn: $deleteAfter)
                .font(.system(size: 16))
                .padding(.horizontal, 17)
                .padding(.vertical, 10)
        }
        .deskCard()

        Button(Installer.haveImage(release) ? "Install" : "Download and Install") {
            installer.start(release, name: name.isEmpty ? "Mac" : name, ramMB: ramGB * 1024, cpus: cpus, keepImage: !deleteAfter, diskGiB: diskGiB,
                            softwareCompatibility: softwareCompatibility)
        }
        .buttonStyle(DeskButtonStyle(enabled: jitReady && !Device.chipTooOld))
        .disabled(!jitReady || Device.chipTooOld)
        .padding(.top, 20)
        Text(startHint)
            .font(.system(size: 13))
            .foregroundStyle(Desk.dim)
            .multilineTextAlignment(.center)
            .padding(.top, 10)
        if !jitReady && !Device.chipTooOld {
            // Before any Mac exists, this is the only place to ask for JIT (#23).
            Button("Turn On JIT") { jit.enable() }
                .buttonStyle(DeskButtonStyle())
                .padding(.top, 12)
        }
    }

    private func versionRow(_ r: MacOSRelease) -> some View {
        HStack {
            VStack(alignment: .leading, spacing: 2) {
                Text(r.name).font(.system(size: 16, weight: .medium)).foregroundStyle(Desk.text)
                if let size = Installer.imageSize(r) {
                    Text("Downloaded, \(ByteText.floored(size))").font(.system(size: 13)).foregroundStyle(Desk.good)
                } else if let part = Installer.partSize(r) {
                    Text("\(ByteText.floored(part)) of \(ByteText.floored(r.bytes)) downloaded: goes on from there")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                } else {
                    Text("\(ByteText.floored(r.bytes)) download").font(.system(size: 13)).foregroundStyle(Desk.dim)
                }
            }
            Spacer()
            if release == r { Image(systemName: "checkmark").font(.system(size: 15, weight: .bold)).foregroundStyle(Desk.accentLight) }
        }
        .padding(.horizontal, 17)
        .padding(.vertical, 12)
        .contentShape(Rectangle())
    }

    /// The trash beside a version row with an image (or the part of one) on this device, built
    /// in from a file or downloaded. Restore images are 15-25 GB, so deleting one should be
    /// easy to find; not while the install is busy with it.
    @ViewBuilder private func deleteButton(_ r: MacOSRelease) -> some View {
        if (Installer.haveImage(r) || Installer.partSize(r) != nil) && !installer.busy {
            Button { confirmDeleteDownload = r } label: {
                Image(systemName: "trash")
                    .font(.system(size: 15, weight: .medium))
                    .foregroundStyle(Desk.dim)
                    .frame(width: 44, height: 44)
                    .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .accessibilityLabel(r.id == "imported" ? "Delete the imported image" : "Delete the \(r.name) download")
            .padding(.trailing, 6)
        }
    }

    // MARK: Going

    private static let stages = ["Download", "Start installer", "Write macOS", "Check macOS", "Finish"]

    /// The line under the Install button: why it cannot start yet, or what to do before it can. It was one nested
    /// ternary whose middle arm interpolated two values, which is the shape Swift 6 stopped type-checking elsewhere
    /// (MacSettingsView.swift:131); the arms and their order are unchanged.
    private var startHint: String {
        if Device.chipTooOld { return Device.chipTooOldText }
        if jitReady {
            let free = ByteText.floored(Installer.spaceNeeded(release))
            return "Keep Henge open and the \(Device.name) plugged in. Needs about \(free) free."
        }
        return JITBootstrap.lastFailure ?? "Turn on JIT first. \(jit.automaticDescription)"
    }

    /// The big percentage in the progress view, out of the timeline's expression: Int(fraction * 100) inside an
    /// interpolation is a conversion the type checker has to solve along with the Text and its font chain.
    private var percentText: String { "\(Int(fraction * 100))%" }

    /// "Step 2 of 5", used until timeLeft has an estimate.
    private var stepText: String { "Step \(stage + 1) of \(Self.stages.count)" }

    private var stage: Int {
        switch installer.phase {
        case .downloading: return 0
        case .preparing: return 1
        default:
            switch installer.step {
            case 0, 1: return 1
            case 2: return 2
            case 3: return 3
            default: return 4
            }
        }
    }

    /// The symbol beside the big percent: the work being done right now, not only the stage
    /// it sits in. The restore goes back and forth over writing and checking for several
    /// rounds, and the Finish stage holds the firmware, the system files and the last wait
    /// as its own phases — each with its own icon, where one stage icon named them all. The
    /// steps list below keeps its five names; the figure's icon follows the phase in them.
    private var stageSymbol: String {
        switch installer.phase {
        case .downloading: return "arrow.down.circle.fill"
        case .preparing: return "power.circle.fill"
        default:
            switch installer.step {
            case 0, 1: return "power.circle.fill"    // Start installer
            case 2: return "internaldrive.fill"      // Write macOS
            case 3: return "checkmark.shield.fill"   // Check macOS
            case 4: return "cpu.fill"                // Installing firmware
            case 6, 7: return "shippingbox.fill"     // Installing system files
            default: return "flag.checkered"         // Finish
            }
        }
    }

    /// The waiting wheel's angle after `t` seconds of turning: the plain spin's own speed
    /// (a turn in 1.4) for two seconds, slowed to about two fifths — moving, never stopped —
    /// for the two after, then back to normal, over and over. Each four-second period turns
    /// exactly twice, so the seam where one loop hands to the next is invisible.
    private static func wheelAngle(_ t: TimeInterval) -> Double {
        let fast = 360 / 1.4
        let slow = 360 - fast
        let u = max(t, 0).truncatingRemainder(dividingBy: 4)
        let turned = u < 2 ? u * fast : 2 * fast + (u - 2) * slow
        return turned.truncatingRemainder(dividingBy: 360)
    }

    /// The mark at the end of a step's row: a tick once the step is behind, a turning
    /// indicator while it is the stage, nothing ahead. On iOS 18 and later it is one symbol
    /// whose name changes, so the spinner gives way to the tick by the symbol replace rather
    /// than one view leaving as the next arrives. The turn is the view's own, driven by the
    /// timeline: it breathes — normal speed for two seconds, slowed (never stopped) for two
    /// more, back to normal, over and over — where the rotate effect's repeating kept
    /// stopping between turns and a flat repeatForever ran like a metronome. iOS 17 has
    /// neither, so there it is the tick and the system's own spinner as they were.
    @ViewBuilder private func stepMark(_ i: Int) -> some View {
        if #available(iOS 18.0, *) {
            if i <= stage {
                TimelineView(.animation(minimumInterval: 1.0 / 30.0,
                                        paused: i != stage || reduceMotion)) { wheel in
                    Image(systemName: i < stage ? "checkmark" : "progress.indicator")
                        .font(.system(size: 15, weight: i < stage ? .bold : .regular))
                        .foregroundStyle(i < stage ? Desk.good : Desk.dim)
                        .rotationEffect(.degrees(i < stage || reduceMotion ? 0
                                                 : Self.wheelAngle(wheel.date.timeIntervalSinceNow)))
                        .contentTransition(reduceMotion ? .identity : .symbolEffect(.replace))
                        .animation(reduceMotion ? nil : DeskMotion.press, value: stage)
                }
            }
        } else if i < stage {
            Image(systemName: "checkmark").font(.system(size: 15, weight: .bold)).foregroundStyle(Desk.good)
        } else if i == stage {
            ProgressView().controlSize(.small)
        }
    }

    private var fraction: Double {
        if case .downloading = installer.phase {
            return installer.expected > 0 ? Double(installer.received) / Double(installer.expected) : 0
        }
        return installer.stepProgress
    }

    /// From how this step has gone so far; nothing until there is enough to go on.
    private var timeLeft: String? {
        let elapsed = Date().timeIntervalSince(stageStarted)
        guard stageSeen == stage, fraction > 0.03, fraction < 1, elapsed > 10 else { return nil }
        let minutes = Int((elapsed / fraction * (1 - fraction) / 60).rounded(.up))
        return minutes <= 1 ? "About a minute left in this step" : "About \(minutes) minutes left in this step"
    }

    @ViewBuilder private var progress: some View {
        TimelineView(.periodic(from: .now, by: 1)) { _ in
            let timeLine = timeLeft ?? stepText
            VStack(alignment: .leading, spacing: 0) {
                HStack(alignment: .firstTextBaseline, spacing: 12) {
                    // The stage's symbol, at the percent's own size and on its baseline.
                    // The pill icons' touch, on this figure's own symbol: it lifts and
                    // holds while the finger is down, and bounces once at the lift —
                    // purely for the feel of it, the icon does nothing else. A gesture
                    // and not a button, so the baseline with the percent stays put.
                    Image(systemName: stageSymbol)
                        .font(.system(size: 66, weight: .semibold))
                        .foregroundStyle(Desk.accentLight)
                        .offset(y: symbolDown ? -4 : 0)
                        .animation(reduceMotion ? nil : DeskMotion.press, value: symbolDown)
                        .symbolEffect(.bounce, options: .nonRepeating, value: reduceMotion ? 0 : symbolLifts)
                        .contentTransition(reduceMotion ? .identity : .symbolEffect(.replace))
                        .animation(reduceMotion ? nil : DeskMotion.press, value: stageSymbol)
                        .onLongPressGesture(minimumDuration: .infinity, pressing: { down in
                            guard !reduceMotion else { return }
                            if down {
                                symbolDown = true
                            } else {
                                symbolDown = false
                                symbolLifts += 1
                            }
                        }, perform: {})
                    // The figure rolls to its new value instead of cutting to it.
                    Text(percentText)
                        .font(.system(size: 66, weight: .bold))
                        .monospacedDigit()
                        .contentTransition(reduceMotion ? .identity : .numericText())
                        .animation(reduceMotion ? nil : DeskMotion.glide, value: percentText)
                }
                Text(timeLine)
                    .font(.system(size: 15))
                    .foregroundStyle(Desk.dim)
                    .contentTransition(reduceMotion ? .identity : .numericText())
                    .animation(reduceMotion ? nil : DeskMotion.glide, value: timeLine)
                    .padding(.top, 2)
                    .padding(.bottom, 16)
                DeskBar(fraction: fraction, height: 11)
            }
            .padding(.horizontal, 20)
            .padding(.vertical, 24)
            .frame(maxWidth: .infinity, alignment: .leading)
            .deskCard(radius: 30)
        }
        // The gap the finished and failed cards keep under the page's title: the
        // Installing card had none, so the title sat glued to it.
        .padding(.top, 8)
        .onChange(of: stage) { value in
            stageSeen = value
            stageStarted = Date()
        }
        .onAppear {
            stageSeen = stage
            stageStarted = Date()
        }

        DeskHeading("Steps", symbol: "list.number")
        VStack(spacing: 0) {
            ForEach(Array(Self.stages.enumerated()), id: \.offset) { i, title in
                HStack {
                    Text(title)
                        .font(.system(size: 16, weight: i == stage ? .semibold : .regular))
                        .foregroundStyle(i > stage ? Desk.faint : Desk.text)
                    Spacer()
                    stepMark(i)
                }
                .padding(.horizontal, 17)
                .padding(.vertical, 13)
                if i < Self.stages.count - 1 { Rectangle().fill(Desk.hairline).frame(height: 0.5) }
            }
        }
        .deskCard()

        Button(details ? "Hide details" : "Show details") { withAnimation { details.toggle() } }
            .font(.system(size: 15, weight: .semibold))
            .foregroundStyle(Desk.accentLight)
            .padding(.top, 14)
        if details {
            VStack(spacing: 12) {
                if case .installing = installer.phase {
                    BootDisplay(display: display, role: .device)
                        .aspectRatio(16.0 / 10.0, contentMode: .fit)
                        .clipShape(RoundedRectangle(cornerRadius: 15, style: .continuous))
                }
                LogTail()
            }
            .padding(14)
            .deskCard()
            .padding(.top, 10)
        }
    }

    private func finished(_ text: String) -> some View {
        VStack(spacing: 14) {
            Image(systemName: "checkmark.circle.fill").font(.system(size: 54)).foregroundStyle(Desk.good).padding(.top, 8)
            Text("Installed").font(.system(size: 24, weight: .bold))
            Text(text).font(.system(size: 15)).foregroundStyle(Desk.dim).multilineTextAlignment(.center)
        }
        .padding(20)
        .frame(maxWidth: .infinity)
        .deskCard(radius: 30)
        .padding(.top, 8)
    }

    @ViewBuilder private func failed(_ text: String) -> some View {
        VStack(alignment: .leading, spacing: 10) {
            Text("It did not work").font(.system(size: 22, weight: .bold))
            Text(text).font(.system(size: 15))
            Text("Quit Henge (swipe it away) and open it again before trying again: only one Mac can start per launch.")
                .font(.system(size: 13)).foregroundStyle(Desk.dim)
            Button("Back") { installer.reset() }.buttonStyle(DeskButtonStyle()).padding(.top, 6)
        }
        .padding(18)
        .deskCard(radius: 30)
        .padding(.top, 8)
        DeskHeading("Log", symbol: "doc.plaintext")
        LogTail().padding(14).frame(maxWidth: .infinity, alignment: .leading).deskCard()
    }
}

/// The last lines of Henge's log.
private struct LogTail: View {
    @State private var lines: [String] = []

    var body: some View {
        VStack(alignment: .leading, spacing: 1) {
            ForEach(Array(lines.enumerated()), id: \.offset) { _, line in
                Text(line).font(.system(size: 9, design: .monospaced)).foregroundStyle(.secondary).lineLimit(2)
            }
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .task {
            while !Task.isCancelled {
                lines = Array(HengeLog.recentLines(14))
                try? await Task.sleep(nanoseconds: 1_000_000_000)
            }
        }
    }
}
