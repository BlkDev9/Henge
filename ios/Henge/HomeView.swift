import SwiftUI
import UIKit
import UniformTypeIdentifiers

/// Your Mac as you left it, and one big button.
struct HomeView: View {
    @ObservedObject private var machines = Machines.shared
    @ObservedObject private var jit = JITCoordinator.shared
    @ObservedObject private var installer = Installer.shared
    @Binding var running: VirtualMac?
    @Binding var tab: RootView.Tab
    /// Bumped when the Macs pill is pressed while this tab is on: the stack pops to its top.
    let popToken: Int
    /// Kept current with whether this stack sits on a pushed page: the root's scroll edge
    /// stands down while it is, so the pushed page's back button is never under it.
    @Binding var pushed: Bool
    @State private var picking = false
    @State private var jitReady = JITBootstrap.ready
    @State private var chosen: UUID?
    @State private var path = NavigationPath()
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    /// The page arrives once: cards settle into place with a single spring.
    @State private var arrived = false
    /// The version swaps for the build's commit for two seconds; tapping the commit copies it,
    /// and the copy icon is a checkmark while it says so.
    @State private var commitShown = false
    @State private var commitCopied = false
    @State private var commitHide: Task<Void, Never>?

    /// The Mac on show: the one picked, or the one used last.
    private var mac: VirtualMac? {
        if let chosen, let mac = machines.all.first(where: { $0.id == chosen }) { return mac }
        return machines.all.max { ($0.lastUsed ?? $0.added) < ($1.lastUsed ?? $1.added) }
    }

    /// The swap's states: what the block shows while it is blurred (the Mac that was on
    /// show, until the swap's quiet moment replaces it), and how blurred it is.
    @State private var shownMac: VirtualMac?
    @State private var swapBlur: CGFloat = 0
    @State private var swapScale: CGFloat = 1

    /// What the block renders: the live choice, except mid-swap, when the frozen Mac shows
    /// under the blur.
    private var blockMac: VirtualMac? { swapBlur > 0 ? (shownMac ?? mac) : mac }

    var body: some View {
        NavigationStack(path: $path) {
            ScrollView {
                VStack(spacing: 14) {
                    header
                    notices
                    if let blockMac {
                        // The shown Mac's whole block. A swap blurs this away, swaps the
                        // next Mac in while nothing can be read, and unblurs it into place.
                        VStack(spacing: 14) {
                            MacHero(mac: blockMac, jitReady: jitReady, start: { running = blockMac }, turnOnJIT: { jit.enable() },
                                    jitNote: jitReady ? nil : (JITBootstrap.lastFailure ?? jit.automaticDescription))
                            HStack(spacing: 10) {
                                FactTile(title: "Disk", value: ByteText.floored(blockMac.bytesUsed))
                                FactTile(title: "Last used", value: blockMac.lastUsedText)
                            }
                            others(besides: blockMac)
                        }
                        .blur(radius: swapBlur)
                        .scaleEffect(swapScale)
                        .transition(.opacity)
                    } else {
                        firstMac
                            .transition(.opacity)
                    }
                }
                .padding(.horizontal, 16)
                .padding(.top, Desk.pageTop) // the same title height as Install and Settings
                .padding(.bottom, 24)
                .deskColumn()
                .opacity(arrived ? 1 : 0)
                .scaleEffect(arrived ? 1 : 0.98, anchor: .top)
                .animation(reduceMotion ? nil : DeskMotion.appear, value: mac == nil)
            }
            .background(Desk.page)
            // The bar would only ever be an empty slab over the title when this scrolls.
            .deskBarless()
            .navigationDestination(for: VirtualMac.self) { MacSettingsView(mac: $0) }
            .onChange(of: popToken) { _ in path = NavigationPath() }
            .onChange(of: path.count) { pushed = $0 > 0 }
            .onChange(of: mac?.id) { _ in
                guard let target = mac else {
                    shownMac = nil
                    swapBlur = 0
                    swapScale = 1
                    return
                }
                // A swap already under way retargets in place: it unblurs into the newest pick.
                if swapBlur > 0 { shownMac = target } else { swap(to: target) }
            }
            .fileImporter(isPresented: $picking, allowedContentTypes: [.folder]) { result in
                if case let .success(url) = result { machines.importFolder(url) }
            }
            .task {
                while !Task.isCancelled { // the region may be claimed after a hand-off to StikDebug
                    jitReady = JITBootstrap.ready
                    try? await Task.sleep(nanoseconds: 1_000_000_000)
                }
            }
            .task {
                // Arrive after the first frame is on screen: in the same transaction as the
                // appearance, the 0→1 coalesces and the page would simply be there.
                guard !arrived else { return }
                try? await Task.sleep(nanoseconds: 60_000_000)
                guard !Task.isCancelled else { return }
                withAnimation(reduceMotion ? nil : DeskMotion.appear) { arrived = true }
            }
        }
    }

    /// The title, the build's version beside it (tap for the commit; tap the commit to copy it,
    /// with a copy icon beside it), and the JIT state under it.
    private var header: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack(alignment: .firstTextBaseline, spacing: 10) {
                Text("Henge")
                    .font(.system(.largeTitle, design: .rounded, weight: .bold))
                    .foregroundStyle(Desk.text)
                    .deskTitleBlur(active: tab == .macs)
                Button {
                    if commitShown { copyCommit() } else { showCommit() }
                } label: {
                    ZStack(alignment: .leading) {
                        Text(HengeBuild.version).opacity(commitShown ? 0 : 1)
                        HStack(spacing: 4) {
                            Text(HengeBuild.commit)
                            Image(systemName: commitCopied ? "checkmark" : "doc.on.doc")
                                .font(.system(size: 11, weight: .semibold))
                                .accessibilityHidden(true)
                        }
                        .opacity(commitShown ? 1 : 0)
                    }
                    .font(.system(size: 15, weight: .medium, design: .monospaced))
                    .foregroundStyle(Desk.dim)
                    .animation(.easeInOut(duration: 0.25), value: commitShown)
                }
                .buttonStyle(.plain)
                .accessibilityLabel(commitShown ? "Copy the commit \(HengeBuild.commit)" : "Version \(HengeBuild.version)")
            }
            JITBadge(ready: jitReady)
        }
        .padding(.leading, 8)
        .frame(maxWidth: .infinity, alignment: .leading)
    }

    private func showCommit() {
        commitHide?.cancel()
        commitCopied = false
        commitShown = true
        commitHide = Task {
            try? await Task.sleep(nanoseconds: 2_000_000_000)
            guard !Task.isCancelled else { return }
            commitShown = false
        }
    }

    /// The Mac swap, state-driven rather than a transition: the block blurs away, the next
    /// Mac is swapped in while nothing can be read, and it unblurs into place. A transition
    /// froze halfway whenever another update landed during it — the glow the new Mac's
    /// preview records, for one, re-renders the page mid-animation — and the half-frozen
    /// block stayed dark on the page. State can only ever snap to an end state instead.
    private func swap(to target: VirtualMac) {
        guard !reduceMotion else { return } // the block shows the live Mac: already swapped
        shownMac = blockMac
        withAnimation(.easeInOut(duration: 0.25)) {
            swapBlur = 12
            swapScale = 0.97
        }
        Task {
            try? await Task.sleep(nanoseconds: 260_000_000)
            guard !Task.isCancelled else { swapBlur = 0; swapScale = 1; return }
            shownMac = target
            try? await Task.sleep(nanoseconds: 60_000_000)
            guard !Task.isCancelled else { swapBlur = 0; swapScale = 1; return }
            withAnimation(.spring(duration: 0.5, bounce: 0.12)) {
                swapBlur = 0
                swapScale = 1
            }
        }
    }

    /// Copies the commit and keeps it on show, with its icon a checkmark while it says so;
    /// the version comes back when the last swap's window runs out.
    private func copyCommit() {
        UIPasteboard.general.string = HengeBuild.commit
        commitHide?.cancel()
        commitCopied = true
        commitHide = Task {
            try? await Task.sleep(nanoseconds: 2_000_000_000)
            guard !Task.isCancelled else { return }
            commitCopied = false
            commitShown = false
        }
    }

    @ViewBuilder private var notices: some View {
        VStack(spacing: 10) {
            if Device.chipTooOld {
                NoticeRow(symbol: "exclamationmark.triangle.fill", text: Device.chipTooOldText, tint: Desk.bad)
            }
            if installer.busy {
                Button { tab = .install } label: {
                    NoticeRow(symbol: "arrow.down.circle.fill", text: "Installing \(installer.machineName)…", trailing: "See")
                }
                .buttonStyle(CardButtonStyle())
            }
            if let name = machines.importing {
                NoticeRow(symbol: "square.and.arrow.down.fill",
                          text: machines.unpacked > 0 ? String(format: "Unpacking %@'s disk… %.0f%%", name, machines.unpacked * 100) : "Bringing in \(name)…")
            }
            if let error = machines.lastError {
                NoticeRow(symbol: "exclamationmark.triangle.fill", text: error, tint: Desk.bad)
            }
        }
        // A notice is news: it slides in from the top edge the page reads from, and leaves the same way.
        .transition(reduceMotion ? .opacity : .move(edge: .top).combined(with: .opacity))
        .animation(reduceMotion ? nil : DeskMotion.panel, value: installer.busy)
        .animation(reduceMotion ? nil : DeskMotion.panel, value: machines.importing)
        .animation(reduceMotion ? nil : DeskMotion.panel, value: machines.lastError)
    }

    private var firstMac: some View {
        VStack(spacing: 14) {
            Image(systemName: "macwindow.on.rectangle")
                .font(.system(size: 54, weight: .light))
                .foregroundStyle(Desk.accentLight)
                .frame(maxWidth: .infinity)
                .frame(height: 190)
                .background(Desk.raised.opacity(0.5), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
            Text("No Mac yet").font(.system(size: 24, weight: .bold))
            Text("Install macOS on this \(Device.name), or bring in a Mac made on a computer.")
                .font(.system(size: 15)).foregroundStyle(Desk.dim).multilineTextAlignment(.center)
            Button("Install macOS") { tab = .install }.buttonStyle(DeskButtonStyle(corner: 16))
            Button("Bring in a Mac") { picking = true }
                .font(.system(size: 15, weight: .semibold)).foregroundStyle(Desk.accentLight)
        }
        .padding(14)
        .deskCard(radius: 30)
    }

    @ViewBuilder private func others(besides shown: VirtualMac) -> some View {
        let rest = machines.all.filter { $0.id != shown.id }
        if !rest.isEmpty {
            DeskHeading("Other Macs")
            VStack(spacing: 0) {
                ForEach(rest) { other in
                    Button { chosen = other.id } label: {
                        HStack {
                            VStack(alignment: .leading, spacing: 2) {
                                Text(other.name).font(.system(size: 16, weight: .medium)).foregroundStyle(Desk.text)
                                Text(InstantResume.hasSave(for: other) ? "\(other.summary) · Paused" : other.summary)
                                    .font(.system(size: 13)).foregroundStyle(Desk.dim)
                            }
                            Spacer()
                            Image(systemName: "chevron.right").font(.system(size: 13, weight: .semibold)).foregroundStyle(Desk.faint)
                        }
                        .padding(.horizontal, 17)
                        .padding(.vertical, 12)
                        .contentShape(Rectangle())
                    }
                    .buttonStyle(CardButtonStyle())
                    if other.id != rest.last?.id { Rectangle().fill(Desk.hairline).frame(height: 0.5) }
                }
            }
            .deskCard()
        }
    }
}

extension VirtualMac {
    var bytesUsed: Int64 {
        Int64((try? disk.resourceValues(forKeys: [.totalFileAllocatedSizeKey]))?.totalFileAllocatedSize ?? 0)
    }

    var lastUsedText: String {
        guard let lastUsed else { return "Never" }
        if Calendar.current.isDateInToday(lastUsed) { return "Today" }
        if Calendar.current.isDateInYesterday(lastUsed) { return "Yesterday" }
        return lastUsed.formatted(.dateTime.month(.abbreviated).day())
    }

    var summary: String {
        var parts: [String] = []
        if let osName { parts.append(osName) }
        parts.append("\(ramMB / 1024) GB")
        return parts.joined(separator: " · ")
    }
}

/// The picture of the Mac, its name, and Start.
private struct MacHero: View {
    let mac: VirtualMac
    let jitReady: Bool
    let start: () -> Void
    let turnOnJIT: () -> Void
    let jitNote: String?
    @AppStorage("henge.cpus") private var cpus = 3 // see MacSettingsView: 3 keeps the host a core
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

        @State private var confirmFresh = false

    /// When it was paused, if it was (InstantResume).
    private var pausedAt: Date? { InstantResume.hasSave(for: mac) ? InstantResume.savedAt(for: mac) ?? Date() : nil }

    var body: some View {
        VStack(spacing: 0) {
            NavigationLink(value: mac) {
                VStack(spacing: 0) {
                    preview
                    HStack {
                        Text(mac.name)
                            .font(.system(.title2, design: .rounded, weight: .bold))
                            .foregroundStyle(Desk.text).lineLimit(1)
                        Spacer()
                        Image(systemName: "chevron.right").font(.system(size: 13, weight: .semibold)).foregroundStyle(Desk.faint)
                    }
                    .padding(.top, 15)
                    .padding(.horizontal, 5)
                    Text("\(mac.summary) · \(cpus) CPUs")
                        .font(.system(size: 15))
                        .foregroundStyle(Desk.dim)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(.horizontal, 5)
                        .padding(.top, 3)
                }
            }
            .buttonStyle(.plain)
            if let pausedAt {
                TimelineView(.periodic(from: .now, by: 30)) { _ in
                    Label("Paused \(pausedAt.formatted(.relative(presentation: .named)))", systemImage: "pause.circle.fill")
                        .font(.system(size: 15, weight: .medium))
                        .foregroundStyle(Desk.accentLight)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(.horizontal, 5)
                        .padding(.top, 8)
                }
            }
            if jitReady {
                Button(action: start) {
                    if pausedAt != nil {
                        Label("Resume", systemImage: "play.fill")
                    } else {
                        Label("Start", systemImage: "play.fill")
                    }
                }
                .buttonStyle(DeskButtonStyle(corner: 16))
                .padding(.top, 15)
                if pausedAt != nil {
                    Button("Start Up Fresh Instead") { confirmFresh = true }
                        .font(.system(size: 15, weight: .semibold))
                        .foregroundStyle(Desk.accentLight)
                        .padding(.top, 12)
                        .confirmationDialog("Start \(mac.name) up fresh?", isPresented: $confirmFresh, titleVisibility: .visible) {
                            Button("Start Up Fresh", role: .destructive) {
                                InstantResume.discard(for: mac)
                                start()
                            }
                        } message: {
                            Text("The paused Mac is thrown away and it starts up as after a power cut. Anything not saved on it is lost.")
                        }
                }
            } else {
                if let jitNote {
                    Text(jitNote).font(.system(size: 13)).foregroundStyle(Desk.dim)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(.horizontal, 5)
                        .padding(.top, 10)
                }
                Button("Turn On JIT", action: turnOnJIT)
                    .buttonStyle(DeskButtonStyle(corner: 16))
                    .padding(.top, 15)
            }
        }
        .padding(14)
        .deskCard(radius: 30)
    }

    @ViewBuilder private var preview: some View {
        let image = UIImage(contentsOfFile: MacPreview.file(for: mac).path)
        let average = image.flatMap { $0.cgImage }.flatMap { MacPreview.average(colorIn: $0) } ?? Desk.glow
        ZStack {
            Desk.raised.opacity(0.5)
            if let image {
                Image(uiImage: image).resizable().aspectRatio(contentMode: .fill)
            } else {
                Image(systemName: "macwindow.on.rectangle")
                    .font(.system(size: 46, weight: .light))
                    .foregroundStyle(Desk.faint)
            }
        }
        .aspectRatio(mac.aspect, contentMode: .fit)
        .clipShape(RoundedRectangle(cornerRadius: 18, style: .continuous))
        .overlay(RoundedRectangle(cornerRadius: 18, style: .continuous).stroke(Desk.hairline, lineWidth: 0.5))
        // The screen's own light, in the last frame's average colour: a yellow wallpaper casts
        // yellow light. Wider spread, quieter, so it reads as the room lit by the screen rather
        // than a halo round it. A screen too dark to throw light draws none: a dark halo over
        // a pale card would read as a shadow.
        .background {
            if !DeskGlow.throwsNoLight(average) {
                RoundedRectangle(cornerRadius: 26, style: .continuous)
                    .fill(average.opacity(0.2))
                    .blur(radius: 34)
                    .padding(-24)
            }
        }
        .accessibilityHidden(true)
        .task(id: "\(mac.id)-\(previewStamp)") {
            // The same light drives the app's accent: record it, so every page and the next
            // opening take this screen's hue. Keyed on the picture's own stamp, so a new
            // frame a session saved is measured too.
            guard let cg = image?.cgImage, let measured = MacPreview.average(colorIn: cg) else { return }
            DeskGlow.shared.set(measured)
        }
    }

    /// When the preview picture was last written: a session saving a new frame changes it,
    /// and that is what the glow's task watches.
    private var previewStamp: TimeInterval {
        let attributes = try? FileManager.default.attributesOfItem(atPath: MacPreview.file(for: mac).path)
        return (attributes?[.modificationDate] as? Date)?.timeIntervalSince1970 ?? 0
    }
}

/// The app's version, and the commit it was built from (package_ipa.sh stamps HengeBuildCommit).
enum HengeBuild {
    static var version: String { Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "?" }
    static var commit: String { Bundle.main.object(forInfoDictionaryKey: "HengeBuildCommit") as? String ?? "unknown" }
}

/// JIT on or off. Off is a state wanting attention: its capsule shows it in the warning colour, still.
private struct JITBadge: View {
    let ready: Bool
    var body: some View {
        Text(ready ? "JIT on" : "JIT off")
            .font(.system(size: 13, weight: .semibold))
            .foregroundStyle(ready ? Desk.good : Desk.warn)
            .padding(.horizontal, 11)
            .padding(.vertical, 5)
            .background((ready ? Desk.good : Desk.warn).opacity(0.13), in: Capsule())
            .animation(DeskMotion.press, value: ready)
    }
}

private struct FactTile: View {
    let title: String
    let value: String
    var body: some View {
        VStack(alignment: .leading, spacing: 3) {
            Text(title).font(.system(size: 13)).foregroundStyle(Desk.dim)
            Text(value)
                .font(.system(.title3, design: .rounded, weight: .bold))
                .foregroundStyle(Desk.text).lineLimit(1).minimumScaleFactor(0.7)
                .contentTransition(.numericText())
                .animation(DeskMotion.press, value: value)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(15)
        .deskCard()
    }
}

struct NoticeRow: View {
    let symbol: String
    let text: String
    var trailing: String?
    var tint: Color = Desk.accentLight

    var body: some View {
        HStack(spacing: 11) {
            Image(systemName: symbol).foregroundStyle(tint)
            Text(text).font(.system(size: 15)).foregroundStyle(Desk.text).multilineTextAlignment(.leading)
                .contentTransition(.numericText())
            Spacer(minLength: 4)
            if let trailing { Text(trailing).font(.system(size: 15, weight: .semibold)).foregroundStyle(Desk.accentLight) }
        }
        .padding(14)
        .deskCard()
    }
}
