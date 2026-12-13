import SwiftUI
import UIKit
import UniformTypeIdentifiers

/// Your Mac as you left it, and one big button.
struct HomeView: View {
    @ObservedObject private var machines = Machines.shared
    @ObservedObject private var jit = JITCoordinator.shared
    @ObservedObject private var installer = Installer.shared
    /// Starts a Mac: the root plays the opening — the hero's preview flying from its place
    /// to the screen, the page fading out under it — and opens the session when it is done.
    let start: (VirtualMac) -> Void
    /// The Mac whose picture is flying to the screen, or the one a session is running:
    /// its hero slot holds empty for the while.
    let zoomingID: UUID?
    @Binding var tab: RootView.Tab
    /// Bumped when the Macs pill is pressed while this tab is on: the stack pops to its top
    /// and the page scrolls up to its title.
    let popToken: Int
    /// Kept current with whether this stack sits on a pushed page: the root's scroll edge
    /// stands down while it is, so the pushed page's back button is never under it.
    @Binding var pushed: Bool
    @State private var picking = false
    @State private var jitReady = JITBootstrap.ready
    @State private var chosen: UUID?
    @State private var path = NavigationPath()
    /// The Mac whose card is on its way out: while another takes the hero, its card is still
    /// drawn over the new one, giving way and dropping toward the list it joins.
    @State private var leaving: VirtualMac?
    /// That card has started to sink. Set a frame after it is drawn, so the tap itself moves
    /// nothing: the old card starts exactly where it stood.
    @State private var sinking = false
    /// The card taking the hero's place has unfolded. False for one frame when it arrives:
    /// its picture folded against its name, its name still at the list's size.
    @State private var unfolding = true
    @State private var switchTask: Task<Void, Never>?
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    /// Where the page's content sits in the window, so a start can see whether its scroll
    /// moved the page at all — and so tell "it is coming up" from "it was already at its top".
    @State private var contentTop: CGFloat?
    /// A start waiting on the page's own scroll: its picture flies once the page has landed.
    @State private var pendingStart: VirtualMac?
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

    var body: some View {
        NavigationStack(path: $path) {
            ScrollViewReader { proxy in
                ScrollView {
                    VStack(spacing: 14) {
                        // Where the page's content sits, for the start's own scroll: read on the
                        // header, so nothing is added to the page to measure it.
                        header
                            .background {
                                GeometryReader { geo in
                                    Color.clear.preference(key: HomeTopKey.self,
                                                           value: geo.frame(in: .global).minY)
                                }
                            }
                        notices
                        if let mac {
                            // Another Mac takes the hero in one move rather than popping:
                            // the card on show gives way and sinks toward the list below,
                            // and the new card's picture unfolds above its name (see switchTo).
                            VStack(spacing: 14) {
                                MacHero(mac: mac, zoomingID: zoomingID,
                                        jitReady: jitReady, start: { beginStart(mac) },
                                        turnOnJIT: { jit.enable() },
                                        jitNote: jitReady ? nil : (JITBootstrap.lastFailure ?? jit.automaticDescription),
                                        revealing: unfolding)
                                    // A card per Mac: the one taking the hero is drawn for the
                                    // first time folded against its name, so nothing of it
                                    // plays the fold backwards when the swap begins, and it
                                    // takes the slot without a cross-fade under the one leaving.
                                    .id(mac.id)
                                    .transition(.identity)
                                    .overlay(alignment: .top) { departing }
                                HStack(spacing: 10) {
                                    FactTile(title: "Disk", value: ByteText.floored(mac.bytesUsed))
                                    FactTile(title: "Last used", value: mac.lastUsedText)
                                }
                                others(besides: mac)
                            }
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
                    // The page's own top, padding and all: scrolled to it, the title is back
                    // under the pill at the height every page starts at.
                    .id(Self.top)
                }
                .background(Desk.page)
                // The bar would only ever be an empty slab over the title when this scrolls.
                .deskBarless()
                .navigationDestination(for: VirtualMac.self) { MacSettingsView(mac: $0) }
                .onPreferenceChange(HomeTopKey.self) { y in
                    if y.isFinite { contentTop = y }
                }
                .onChange(of: popToken) { _ in
                    // The pill of the page already on: back to the top of the stack, and up to
                    // the page's title, as pressing a tab does in iOS.
                    path = NavigationPath()
                    withAnimation(reduceMotion ? nil : DeskMotion.panel) {
                        proxy.scrollTo(Self.top, anchor: .top)
                    }
                }
                .onChange(of: pendingStart?.id) { _ in
                    // A start: the page comes up to its top through its own animation, and the
                    // picture flies once it has landed. Whether it moved at all is read off the
                    // page a frame later, so a page already at its top starts at once instead of
                    // waiting out a scroll that never happened.
                    guard let waiting = pendingStart else { return }
                    pendingStart = nil
                    let before = contentTop
                    withAnimation(reduceMotion ? nil : .easeInOut(duration: 0.3)) {
                        proxy.scrollTo(Self.top, anchor: .top)
                    }
                    Task { @MainActor in
                        try? await Task.sleep(nanoseconds: 60_000_000) // a frame: did it move?
                        let after = contentTop
                        if !reduceMotion, let before, let after, abs(before - after) > 1 {
                            // It is on its way up: the picture leaves when it lands.
                            try? await Task.sleep(nanoseconds: 300_000_000)
                        }
                        start(waiting)
                    }
                }
                .onChange(of: path.count) { pushed = $0 > 0 }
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
    }

    /// The page's own top, for the scrolls the pills and a start ask for.
    private static let top = "home top"

    /// The start's way in: the page comes up to its top first, through its own animation, and
    /// the picture flies once it has landed. The copy leaves from the hero picture's own
    /// rectangle in the window, and that rectangle is only there while the page is not
    /// scrolled past it — scrolled down, the picture flew in from below the fold.
    private func beginStart(_ mac: VirtualMac) {
        pendingStart = mac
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
                    Button { switchTo(other) } label: {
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
                    .buttonStyle(MinimizedMacStyle())
                    if other.id != rest.last?.id { Rectangle().fill(Desk.hairline).frame(height: 0.5) }
                }
            }
            .deskCard()
        }
    }

    /// One Mac handing the hero to another. The card on show gives way at once — it holds its
    /// place, shrinks a little from its own top edge the way a menu's background gives under a
    /// popup, and drops toward the other Macs it is joining — while the card taking the slot is
    /// already there behind it: its picture unfolds from its name up, and its Start rises under
    /// the name. One move, eased, over about 0.8 s.
    private func switchTo(_ other: VirtualMac) {
        guard let shown = mac, shown.id != other.id else { return }
        switchTask?.cancel()
        guard !reduceMotion else { chosen = other.id; return }
        leaving = shown
        sinking = false    // drawn exactly where the card on show stood: the tap moves nothing
        unfolding = false  // the new card's picture waits, folded against its name
        withAnimation(DeskMotion.switchCard) { chosen = other.id }
        switchTask = Task { @MainActor in
            try? await Task.sleep(nanoseconds: 20_000_000) // the frame the new card is drawn on
            guard !Task.isCancelled else { return }
            withAnimation(DeskMotion.switchSink) { sinking = true }
            try? await Task.sleep(nanoseconds: 50_000_000)
            guard !Task.isCancelled else { return }
            withAnimation(DeskMotion.switchUnfold) { unfolding = true }
            try? await Task.sleep(nanoseconds: 860_000_000)
            guard !Task.isCancelled else { return }
            // Nothing of it is left on screen: it is invisible and under the cards below.
            leaving = nil
            sinking = false
        }
    }

    /// The card that was on show, over the one taking its place: it keeps the picture and the
    /// name it had, holds still for its first frame, then gives down and sinks behind the new
    /// card toward the list. It is a drawing, not a control: nothing on it answers a touch,
    /// and it reports no geometry the start's flying picture would read.
    @ViewBuilder private var departing: some View {
        if let leaving {
            MacHero(mac: leaving, zoomingID: nil, jitReady: jitReady,
                    start: {}, turnOnJIT: {}, jitNote: nil, ghost: true)
                .scaleEffect(sinking ? 0.93 : 1, anchor: .top)
                .offset(y: sinking ? 56 : 0)
                .opacity(sinking ? 0 : 1)
                .allowsHitTesting(false)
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
    /// The Mac whose picture is flying to the screen (a start): the slot holds its shape.
    let zoomingID: UUID?
    let jitReady: Bool
    let start: () -> Void
    let turnOnJIT: () -> Void
    let jitNote: String?
    /// The card has just taken the hero's place: its picture is still folded against its
    /// name, its name still at the list's size, its Start still on its way. False for the
    /// one frame a swap starts on, then true; at rest it is true and nothing moves.
    var revealing = true
    /// The same card drawn as the one that was on show: it measures the screen's light for
    /// nothing and reports no geometry, and it has already arrived, whatever `revealing` says.
    var ghost = false
    @AppStorage("henge.cpus") private var cpus = 3 // see MacSettingsView: 3 keeps the host a core
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

        @State private var confirmFresh = false

    /// When it was paused, if it was (InstantResume).
    private var pausedAt: Date? { InstantResume.hasSave(for: mac) ? InstantResume.savedAt(for: mac) ?? Date() : nil }

    /// At rest: the card is where it belongs and nothing of it is still on its way in.
    private var settled: Bool { revealing || ghost }

    var body: some View {
        VStack(spacing: 0) {
            NavigationLink(value: mac) {
                VStack(spacing: 0) {
                    preview
                        // The picture unfolding from just above the name — which was there
                        // already — up to the card's top edge, as the card takes the height
                        // of the hero it replaces.
                        .scaleEffect(x: 1, y: settled ? 1 : 0.04, anchor: .bottom)
                        .opacity(settled ? 1 : 0.15)
                        .animation(reduceMotion ? nil : DeskMotion.switchUnfold, value: revealing)
                    HStack {
                        Text(mac.name)
                            .font(.system(.title2, design: .rounded, weight: .bold))
                            .foregroundStyle(Desk.text).lineLimit(1)
                            // The name the list had, grown to the size the hero's own is.
                            .scaleEffect(settled ? 1 : 0.74, anchor: .leading)
                            .animation(reduceMotion ? nil : DeskMotion.switchUnfold.delay(0.06), value: revealing)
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
                        .opacity(settled ? 1 : 0)
                        .offset(y: settled ? 0 : 7)
                        .animation(reduceMotion ? nil : DeskMotion.switchUnfold.delay(0.12), value: revealing)
                }
            }
            .buttonStyle(.plain)
            VStack(spacing: 0) {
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
            // Start, and whatever else sits under the name, arriving after the picture:
            // nothing but the name and its picture is there when the card lands.
            .opacity(settled ? 1 : 0)
            .offset(y: settled ? 0 : 10)
            .animation(reduceMotion ? nil : DeskMotion.switchUnfold.delay(0.2), value: revealing)
        }
        .padding(14)
        .deskCard(radius: 30)
        // The container itself sizing up into the hero's height with the picture: at rest it
        // is exactly its own size, and on the frame a swap begins it is a hair inside it.
        .scaleEffect(settled ? 1 : 0.97, anchor: .top)
        .animation(reduceMotion ? nil : DeskMotion.switchUnfold, value: revealing)
    }

    @ViewBuilder private var preview: some View {
        if zoomingID == mac.id {
            // The picture is flying to the screen: the slot keeps the card's shape.
            RoundedRectangle(cornerRadius: 18, style: .continuous)
                .fill(Desk.raised.opacity(0.5))
                .aspectRatio(mac.aspect, contentMode: .fit)
        } else {
            previewPicture
        }
    }

    private var previewPicture: some View {
        let image = UIImage(contentsOfFile: MacPreview.file(for: mac).path)
        let average = image.flatMap { $0.cgImage }.flatMap { MacPreview.average(colorIn: $0) } ?? Desk.glow
        // The slot's shape, not the picture's: a frame saved before the Screen card changed
        // the Mac's shape fills this slot, and left to size the hero it pushed the card past
        // the section when the old shape overflowed the new one.
        return Color.clear
            .aspectRatio(mac.aspect, contentMode: .fit)
            .overlay {
                ZStack {
                    Desk.raised.opacity(0.5)
                    if let image {
                        Image(uiImage: image).resizable().scaledToFill()
                    } else {
                        Image(systemName: "macwindow.on.rectangle")
                            .font(.system(size: 46, weight: .light))
                            .foregroundStyle(Desk.faint)
                    }
                }
            }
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
                    .blur(radius: 52)
                    .padding(-24)
            }
        }
        // The start's flying copy leaves from exactly this rectangle (RootView reads the
        // preference): the same picture at the same corner radius, nothing re-laid out. The
        // card on its way out reports nothing: it would name its Mac at the place the card
        // taking the hero is standing.
        .background {
            if !ghost {
                GeometryReader { proxy in
                    Color.clear.preference(key: PreviewFrameKey.self,
                                           value: [mac.id: proxy.frame(in: .global)])
                }
            }
        }
        .accessibilityHidden(true)
        .task(id: "\(mac.id)-\(previewStamp)") {
            // The same light drives the app's accent: record it, so every page and the next
            // opening take this screen's hue. Keyed on the picture's own stamp, so a new
            // frame a session saved is measured too. The card that is leaving measures
            // nothing: its Mac's light is already the accent, and it would be recorded twice.
            guard !ghost else { return }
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

/// Another Mac in the list under the finger: the whole row gives way for as long as it is
/// held, and lets go with the same move, shorter, as its card rises into the hero.
private struct MinimizedMacStyle: ButtonStyle {
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .scaleEffect(configuration.isPressed ? 0.94 : 1)
            .opacity(configuration.isPressed ? 0.85 : 1)
            .animation(reduceMotion ? nil : (configuration.isPressed ? DeskMotion.pressDown : DeskMotion.pressUp),
                       value: configuration.isPressed)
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

/// Where the page's content sits in the window: a start reads it to see whether the scroll it
/// asked for moved anything, or whether the page was already at its top.
private struct HomeTopKey: PreferenceKey {
    static var defaultValue: CGFloat = .nan
    static func reduce(value: inout CGFloat, nextValue: () -> CGFloat) { value = nextValue() }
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
