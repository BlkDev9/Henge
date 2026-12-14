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
    /// The Macs' pictures sit in the hero slot and the list rows: the switch flies the
    /// incoming Mac's picture out of its row into the hero slot while the outgoing one
    /// shrinks back down into the row it now owns. State, not a transition, so an update
    /// landing mid-flight only snaps to the settled page. Nil at rest.
    @State private var flying: SwitchFlight?
    /// The running flight, done: it landed as the flying pictures, and the settled page
    /// takes over only when nothing is left flying. Nil at rest.
    @State private var landed = false
    /// The incoming picture is over the hero slot: the flight's own progress is state —
    /// its end value from the first frame — so "the picture has covered the slot" cannot
    /// be read off it. It is timed instead: set about six tenths into the flight's run,
    /// when the flying picture is most of the way over the slot, and it is what the
    /// hero's words wait on before they cut.
    @State private var covered = false
    /// Where each minimised row and the hero picture sit in the window, read off the rows
    /// themselves for the swap: the flight is drawn between those rectangles.
    @State private var switchFrames: [UUID: CGRect] = [:]
    /// The hero picture's height for the Mac on show, as last drawn: the heights on either
    /// side of a swap are measured against it, never guessed.
    @State private var heroPictureHeight: CGFloat = 0
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    /// Where the page's content sits in the window, so a start can see whether its scroll
    /// moved the page at all — and so tell "it is coming up" from "it was already at its top".
    @State private var contentTop: CGFloat?
    /// A start waiting on the page's own scroll: its picture flies once the page has landed.
    @State private var pendingStart: VirtualMac?
    /// The version swaps for the build's commit for two seconds; tapping the commit copies it,
    /// and the copy icon is a checkmark while it says so.
    @State private var commitShown = false
    @State private var commitCopied = false
    @State private var commitHide: Task<Void, Never>?

    /// The Mac on show: the one picked, or the one used last — except while a swap
    /// flies, where the hero keeps reading the leaving Mac until the flight is
    /// actually running. The title and version then cut in instantly, in the same
    /// frame the flying picture starts covering the hero slot: timed with the
    /// picture (never before it, never fading), exactly as it was when the swap
    /// was a crossfade — only the cut, not the fade.
    private var mac: VirtualMac? {
        if let flight = flying, !flight.flying,
           let leaving = machines.all.first(where: { $0.id == flight.from.id }) {
            return leaving
        }
        if let chosen, let mac = machines.all.first(where: { $0.id == chosen }) { return mac }
        return machines.all.max { ($0.lastUsed ?? $0.added) < ($1.lastUsed ?? $1.added) }
    }

    /// The accent on show: at rest, the shown Mac's own tagged glow; mid-swap, a blend
    /// between the leaving Mac's glow and the incoming one's, driven by the flight's
    /// progress (`swapProgress`). Both colours are the two Macs' tagged glows, known
    /// before the flight starts, so the change happens during the swap — never measured
    /// at its end. Outside a swap this is simply `Desk.accent`.
    ///
    /// The progress is animated on the flight's own curve, set with `flying` in
    /// `switchTo`; and where a surrounding transaction cancelled that animation — the
    /// settled page's `.transaction { $0.animation = nil }`, which wraps this read — the
    /// restore in `deskAccentNow`'s caller puts the flight's own animation back, for the
    /// same reason `DeskTitleBlur` restores its own: the colours are computed inside that
    /// cancelled transaction, so without the restore the flight's animation is stripped
    /// exactly where the blend is read, and the palette jumps between its end colours
    /// instead of travelling. Mid-flight only: at rest nothing is restored, and a
    /// cancelled transaction still snaps, exactly as the settled page intends.
    private var deskAccentNow: (accent: Color, accentLight: Color) {
        guard let flight = flying, flight.flying else {
            return (Desk.accent, Desk.accentLight)
        }
        let t = flight.swapProgress
        return (Desk.blend(DeskGlow.shared.color(for: flight.from), DeskGlow.shared.color(for: flight.to), t: t, kind: .accent),
                Desk.blend(DeskGlow.shared.color(for: flight.from), DeskGlow.shared.color(for: flight.to), t: t, kind: .accentLight))
    }

    /// The same blend, as the value published to the root for its chrome: nil at rest
    /// (nothing published, the pill answers the recorded glow as always) and the
    /// in-flight pair while a swap runs, so the pill fades-switches with the Start
    /// button instead of waiting for the landing and switching at once.
    private var deskAccentBlendNow: DeskAccentBlend? {
        guard let flight = flying, flight.flying else { return nil }
        let pair = deskAccentNow
        return DeskAccentBlend(accent: pair.accent, accentLight: pair.accentLight)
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
                            // the incoming Mac's picture flies out of its row up into the
                            // hero slot while the outgoing one shrinks back into its row,
                            // and its title cuts in instantly the frame the flight starts
                            // covering the slot (see `mac`).
                            // The settled page only takes over once the flying pictures land.
                            VStack(spacing: 0) {
                                hero(mac)
                                    .padding(.bottom, 14)
                                HStack(spacing: 10) {
                                    FactTile(title: "Disk", value: ByteText.floored(mac.bytesUsed))
                                    FactTile(title: "Last used", value: mac.lastUsedText)
                                }
                                .padding(.bottom, 14)
                                others(besides: mac)
                            }
                            // While the pictures fly, the page is the settled one underneath
                            // them, and a cancelled animation there must not freeze a frame:
                            // the pictures and the hero's words carry the swap on state
                            // (`flying`, `swapProgress`), so an update landing mid-flight
                            // only snaps to the settled page. The hero's title and the
                            // minimized row's title need their animation to survive this
                            // transaction — they blur in on the flight's progress — so
                            // each carries its own, set in the same transaction as the
                            // flight (`switchTo`): the modifier restores it only if a
                            // surrounding transaction cancelled it, and only mid-flight.
                            // The accent is the third exception, and the one that was
                            // missing: it is read from `swapProgress` *inside* this
                            // cancelled transaction (the `deskAccent` environment and the
                            // preferred blend below), so with no restore of its own the
                            // flight's animation was stripped exactly where the colours
                            // are computed — the blend jumped between its end colours
                            // instead of travelling. `deskAccentNow` carries the restore:
                            // mid-flight only, the flight's own animation, so the palette
                            // changes *during* the swap, not at its end. At rest nothing
                            // is restored, and a cancelled transaction still snaps.
                            .transaction { $0.animation = nil }
                            .transaction { swap in
                                if swap.animation == nil, let flight = flying, flight.flying {
                                    swap.animation = reduceMotion ? nil : DeskMotion.switchFly
                                }
                            }
                            .transition(.opacity)
                            .environment(\.deskAccent, deskAccentNow)
                            // The same blend, published to the root: the tab pill (outside
                            // this page, reading the recorded glow directly) would
                            // otherwise wait for the flight to land and then switch
                            // instantly, while the Start button — inside the page —
                            // already blends. Publishing lets the pill fade-switch with
                            // it, on the same progress.
                            .deskPublishAccent(deskAccentBlendNow)
                        } else {
                            firstMac
                                .transition(.opacity)
                        }
                    }
                    .padding(.horizontal, 16)
                    .padding(.top, Desk.pageTop) // the same title height as Install and Settings
                    .padding(.bottom, 24)
                    .deskColumn()
                    // No entrance of its own: the page's switch carries this content
                    // (the root's one spring in `page(_:_:)`), from its first frame.
                    // A second, here-local arrive used to replay whenever this content
                    // flipped between empty and a Mac, scaling the top of the page in
                    // late and again, a frame behind the switch that carried it.
                    // The page's own top, padding and all: scrolled to it, the title is back
                    // under the pill at the height every page starts at.
                    .id(Self.top)
                }
                .background(Desk.page)
                // A swap plays out over this page, in window space: the flying pictures
                // sit above everything else on it, moving on their own rectangles.
                .overlay(alignment: .topLeading) { switchOverlay }
                .allowsHitTesting(flying == nil)
                // The bar would only ever be an empty slab over the title when this scrolls.
                .deskBarless()
                .navigationDestination(for: VirtualMac.self) { MacSettingsView(mac: $0) }
                .onPreferenceChange(SwitchFrameKey.self) { frames in
                    for (id, frame) in frames where frame.width > 0 { switchFrames[id] = frame }
                }
                .onChange(of: popToken) { _ in
                    // The pill of the page already on: back to the top of the stack, and up to
                    // the page's title, as pressing a tab does in iOS.
                    path = NavigationPath()
                    withAnimation(reduceMotion ? nil : DeskMotion.panel) {
                        proxy.scrollTo(Self.top, anchor: .top)
                    }
                }
                .onPreferenceChange(HomeTopKey.self) { y in
                    if y.isFinite { contentTop = y }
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
            }
        }
    }

    /// The page's own top, for the scrolls the pills ask for.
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
            // The heading carries its own 18 above and 12 below, like every other
            // section heading in the app, which stands in a zero-spacing stack: the
            // page's section stack is zero-spacing too, and the gaps between the
            // hero, the tiles and this section are each view's own bottom padding.
            DeskHeading("Other Macs")
            VStack(spacing: 0) {
                ForEach(rest) { other in
                    Button { switchTo(other) } label: {
                        HStack {
                            // The outgoing Mac's landing slot: while it flies back up from
                            // the hero it shrinks toward this row's picture corner, and the
                            // row itself waits black for it — nothing moves inside the row.
                            ZStack(alignment: .topLeading) {
                                // The landing slot: a step more present than the hero's own
                                // backing, so a row whose picture is away flying (and the one
                                // still waiting to land) reads as a slot, not a gap.
                                RoundedRectangle(cornerRadius: 5, style: .continuous)
                                    .fill(Desk.raised.opacity(0.75))
                                    .frame(width: 44, height: 44 / other.aspect)
                                // The row's own picture, as it is at rest: the grey slot
                                // behind it only shows while this Mac's picture is away
                                // flying (see `rowPicture`).
                                rowPicture(other)
                            }
                            .background {
                                GeometryReader { proxy in
                                    Color.clear.preference(key: SwitchFrameKey.self,
                                                           value: [other.id: proxy.frame(in: .global)])
                                }
                            }
                            VStack(alignment: .leading, spacing: 2) {
                                // The row's title takes the swap's entrance the way a page
                                // title takes a tab's: blurred while the flight resolves,
                                // clear as it lands — never snapped by the settled page
                                // changing hands under it at the tap.
                                rowTitle(other, progress: rowTitleProgress(for: other))
                                rowSummary(other, progress: rowTitleProgress(for: other))
                            }
                            Spacer()
                            Image(systemName: "chevron.right").font(.system(size: 13, weight: .semibold)).foregroundStyle(Desk.faint)
                        }
                        .padding(.horizontal, 17)
                        .padding(.vertical, 12)
                        .contentShape(Rectangle())
                    }
                    .buttonStyle(MinimizedMacStyle())
                    // The row's own restore, like its title's: a row born mid-flight sits
                    // under the settled page's cancelled transaction, and its arrival —
                    // or a vacated row's departure — keeps the flight's curve, so the
                    // whole row fades rather than popping in beside the flying picture.
                    .transaction { swap in
                        if swap.animation == nil, rowTitleFlying(other) {
                            swap.animation = reduceMotion ? nil : DeskMotion.switchFly
                        }
                    }
                    if other.id != rest.last?.id { Rectangle().fill(Desk.hairline).frame(height: 0.5) }
                }
            }
            .deskCard()
        }
    }

    /// A row's name, blurred in with the swap like a page title.
    private func rowTitle(_ mac: VirtualMac, progress: Double) -> some View {
        Text(mac.name)
            .font(.system(size: 16, weight: .medium))
            .foregroundStyle(Desk.text)
            .deskTitleBlur(progress: progress)
            // Its own restore of the flight's animation, mid-flight: this text is read
            // inside the settled page's cancelled transaction (see `rowTitleProgress`),
            // which would otherwise snap it. Endpoints included — the run has to
            // start blurred (progress 0) and land clear (progress 1).
            .transaction { swap in
                if swap.animation == nil, rowTitleFlying(mac) {
                    swap.animation = reduceMotion ? nil : DeskMotion.switchFly
                }
            }
            // The blur itself, for a row that is *born* mid-flight: the outgoing Mac's
            // row appears when the flight starts, and a view with no earlier frame
            // cannot animate its own attributes — the blur rides the transition
            // instead, unblurring on the flight's curve as it lands. A row vacated
            // mid-flight (the incoming Mac's, as its picture flies up) runs the same
            // transition in reverse and blurs out.
            .transition(reduceMotion ? .opacity : .deskTitle)
    }

    /// A row's summary line, with the same entrance as its title.
    private func rowSummary(_ mac: VirtualMac, progress: Double) -> some View {
        Text(InstantResume.hasSave(for: mac) ? "\(mac.summary) · Paused" : mac.summary)
            .font(.system(size: 13))
            .foregroundStyle(Desk.dim)
            .deskTitleBlur(progress: progress)
            .transaction { swap in
                if swap.animation == nil, rowTitleFlying(mac) {
                    swap.animation = reduceMotion ? nil : DeskMotion.switchFly
                }
            }
            .transition(reduceMotion ? .opacity : .deskTitle)
    }

    /// How far a row's title has resolved: 1 at rest; while a swap flies, the flight's
    /// progress for the Mac taking the hero (its row's words are the incoming ones) and
    /// for the Mac leaving it (its row now holds the outgoing picture, arriving as the
    /// flight lands); 1 for every other row, whose words never changed.
    ///
    /// Mid-flight this is `swapProgress` itself, and it must be *seen to move*: the
    /// settled page runs under `.transaction { $0.animation = nil }`, which strips the
    /// flight's animation (`fly`/`swapProgress` in `switchTo`, set outside this page)
    /// exactly where this progress is read — so without its own restore the row's title
    /// snapped between blurred-out and clear instead of blurring in, the same defect
    /// the accent blend had. The restore below is the row's own (mid-flight only,
    /// endpoints included: the 0→1 run has to start blurred and land clear, and a
    /// restore that only fires strictly between 0 and 1 misses both ends of it).
    private func rowTitleProgress(for mac: VirtualMac) -> Double {
        guard let flight = flying else { return 1 }
        if flight.to.id == mac.id || flight.from.id == mac.id {
            return flight.swapProgress
        }
        return 1
    }

    /// Whether this row's title is mid-flight, for its animation restore above.
    private func rowTitleFlying(_ mac: VirtualMac) -> Bool {
        guard let flight = flying, flight.flying else { return false }
        return flight.to.id == mac.id || flight.from.id == mac.id
    }

    /// A row's own picture at rest, and while its Mac is moving: the outgoing Mac's picture
    /// arrives as its flight lands — before that the flying copy is still over it — and the
    /// incoming one's left rising out of here at the flight's start, so the slot stands
    /// empty for the while. At rest it is simply the Mac's saved picture, as it always was.
    @ViewBuilder private func rowPicture(_ mac: VirtualMac) -> some View {
        if let flight = flying, flight.from.id == mac.id {
            if landed { switchPicture(mac, image: flight.outgoingImage, width: 44, height: 44 / mac.aspect) }
        } else if let flight = flying, flight.to.id == mac.id {
            if !flight.flying { switchPicture(mac, image: flight.incomingImage, width: 44, height: 44 / mac.aspect) }
        } else {
            switchPicture(mac, image: UIImage(contentsOfFile: MacPreview.file(for: mac).path),
                          width: 44, height: 44 / mac.aspect)
        }
    }

    /// One Mac handing the hero to another: the incoming Mac's picture flies out of its
    /// row up into the hero slot, covering the outgoing one as it lands; the outgoing
    /// picture shrinks down the page into the row it now owns. The hero's title and
    /// version cut in instantly the frame the flight starts covering the slot — before
    /// that the hero keeps reading the leaving Mac (`mac`), with no fade — the palette
    /// blends between the two Macs' tagged glows on the flight's progress
    /// (`deskAccentNow`), and the minimized row's title blurs in like a page title
    /// (`rowTitleProgress`) — all known before the flight starts, so nothing is measured
    /// at its end. Only the two already-loaded pictures move in the overlay, which is
    /// what keeps the swap at the display's speed. Everything is state, so an update
    /// landing mid-flight can only snap to the settled page, never freeze halfway.
    private func switchTo(_ other: VirtualMac) {
        guard let shown = mac, shown.id != other.id else { return }
        guard !reduceMotion, let hero = switchFrames[shown.id],
              let row = switchFrames[other.id], hero.width > 0, row.width > 0 else {
            flying = nil
            landed = false
            chosen = other.id
            return
        }
        // Tag the incoming Mac's glow at the tap: measured now, from its own saved picture,
        // so the accent blend below can start with the flight instead of waiting for the
        // hero's task to measure the new Mac once it has landed. It is *not* recorded as
        // the app's accent here — that is what the blend is for, and recording it now
        // would jump the palette to the new Mac before the flight had moved.
        _ = DeskGlow.shared.color(for: other)
        let flight = SwitchFlight(
            from: shown, to: other,
            heroFrom: hero, heroTo: hero,
            rowFrom: row, rowTo: row,
            incomingImage: UIImage(contentsOfFile: MacPreview.file(for: other).path),
            outgoingImage: UIImage(contentsOfFile: MacPreview.file(for: shown).path))
        flying = flight
        landed = false
        covered = false
        chosen = other.id
        Task { @MainActor in
            // A few frames, not one: the settled page's first render is a heavy one (the
            // hero card swaps, the glow blurs re-lay), and a start that lands on the same
            // commit as it — 16 ms is one frame at 60 Hz, two at 120 — would fold the
            // flight's start into it, and the pictures would be born already flying: the
            // whole swap instantaneous. The pictures hold their rest places for the
            // frames the settled page needs, then fly.
            try? await Task.sleep(nanoseconds: 40_000_000)
            guard flying?.to.id == other.id else { return }
            withAnimation(DeskMotion.switchFly) {
                flying?.flying = true
                flying?.swapProgress = 1
            }
        }
        Task { @MainActor in
            // The covered cut. The flight runs from the flip above for 0.55 s on a
            // late-biased curve, so at six tenths of the run the incoming picture is
            // most of the way over the hero slot — the frame the new words cut in,
            // never before the picture and never fading. Timed, because the flight's
            // progress is state: it reads as its end value from the first frame.
            try? await Task.sleep(nanoseconds: 370_000_000)
            guard flying?.to.id == other.id else { return }
            covered = true
        }
        Task { @MainActor in
            try? await Task.sleep(nanoseconds: 600_000_000)
            guard flying?.to.id == other.id else { return }
            landed = true
            // The palette handoff, in one frame: record the incoming Mac's tagged glow
            // first, then clear the flight with no animation. Until this moment the
            // recorded glow is still the leaving Mac's, and `deskAccentNow`'s blend (at
            // progress 1, the incoming accent) is the only thing showing the new colour;
            // clearing `flying` while the recorded glow is still the old one would fall
            // back to `Desk.accent` for a frame, and the hero's own task recording its
            // glow a moment later would then run yellow→blue a second time. Recording
            // first makes the rest state the identical colour the blend ended on, and
            // `set`'s no-op guard leaves nothing for that later recording to animate.
            DeskGlow.shared.set(DeskGlow.shared.color(for: other))
            var swap = Transaction()
            swap.animation = nil
            swap.disablesAnimations = true
            withTransaction(swap) { flying = nil }
        }
    }

    /// The flying pictures, over the settled page: the incoming one rises out of its row
    /// to cover the hero slot, the outgoing one shrinks down into its row before it.
    @ViewBuilder private var switchOverlay: some View {
        if let flight = flying {
            GeometryReader { geo in
                let origin = geo.frame(in: .global).origin
                let hero = flight.heroTo.offsetBy(dx: -origin.x, dy: -origin.y)
                let row = flight.rowTo.offsetBy(dx: -origin.x, dy: -origin.y)
                let incoming = flight.flying ? hero : row
                let outgoing = flight.flying ? row : hero
                ZStack(alignment: .topLeading) {
                    if !landed {
                        switchPicture(flight.from, image: flight.outgoingImage,
                                      width: flight.flying ? row.width : hero.width,
                                      height: flight.flying ? row.height : hero.height)
                            .offset(x: outgoing.minX, y: outgoing.minY)
                    }
                    switchPicture(flight.to, image: flight.incomingImage,
                                  width: flight.flying ? hero.width : row.width,
                                  height: flight.flying ? hero.height : row.height)
                        .offset(x: incoming.minX, y: incoming.minY)
                }
                .allowsHitTesting(false)
                // The flight's own curve, carried by the flag itself: the pictures' run
                // takes its animation from whatever transaction the flip rides, and any
                // stripped or coalesced one around the tap must not be able to take it —
                // the same insurance the start's flying copy carries
                // (`.animation(_:value:)` on `zoomOut`, HengeApp). The flag flips once per
                // flight, so this fires for the flight alone; the landing's copy handoff
                // (`landed`, 600 ms in) stays unanimated, as the seamless swap it is.
                .animation(reduceMotion ? nil : DeskMotion.switchFly, value: flight.flying)
            }
        }
    }

    /// What the hero reads while a swap is in flight: the Mac leaving, held until the
    /// flight is actually running (`leaving`), then the Mac taking over. Its title and
    /// version cut in at that frame with no fade — the card is drawn as the new Mac
    /// the moment the flying picture begins covering it, timed with the pictures
    /// between the row and the hero slot.
    @ViewBuilder private func hero(_ mac: VirtualMac) -> some View {
        MacHero(mac: mac, zoomingID: zoomingID,
                jitReady: jitReady, start: { beginStart(mac) },
                turnOnJIT: { jit.enable() },
                jitNote: jitReady ? nil : (JITBootstrap.lastFailure ?? jit.automaticDescription),
                pictureHidden: flying != nil,
                swapFlight: flying,
                covered: covered)
            // A card per Mac, with an identity transition: the one taking the hero is
            // drawn already as the hero, so its title is there the moment the flying
            // picture covers the slot.
            .id(mac.id)
            .transition(.identity)
    }

    /// A Mac's picture at a size, with the row's own corners or the hero's, as it flies.
    private func switchPicture(_ mac: VirtualMac, image: UIImage?, width: CGFloat, height: CGFloat) -> some View {
        let heroSize = width > 100
        return ZStack {
            Desk.raised.opacity(0.5)
            if let image {
                Image(uiImage: image).resizable().scaledToFill()
            } else {
                Image(systemName: "macwindow.on.rectangle")
                    .font(.system(size: heroSize ? 46 : 15, weight: .light))
                    .foregroundStyle(Desk.faint)
            }
        }
        .frame(width: width, height: height)
        .clipShape(RoundedRectangle(cornerRadius: heroSize ? 18 : 5, style: .continuous))
        .overlay(RoundedRectangle(cornerRadius: heroSize ? 18 : 5, style: .continuous)
            .stroke(Desk.hairline, lineWidth: 0.5))
        .accessibilityHidden(true)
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
    /// The card's picture is being carried by a flying copy (a hero swap, or a start):
    /// the slot holds its shape, empty.
    var pictureHidden = false
    /// The Mac this card is handing the hero to, while a swap flies, in the form the
    /// title below reads it, so the read is one place: held until the flight is
    /// actually running, and until the incoming picture is over the slot (`covered`,
    /// timed about six tenths into the flight — the flight's own progress is state, its
    /// end value from the first frame, so it cannot say "covered" itself). Until then
    /// the words still read the leaving Mac, so the new title is never there before
    /// the picture is, and never faded in; then the new Mac's words cut in instantly
    /// at full strength. Nil at rest, and once the flight is covered.
    var leaving: VirtualMac? {
        guard let flight = swapFlight, flight.flying, !covered else { return nil }
        return flight.from
    }
    /// The swap in flight, when this card is the one taking (or keeping) the hero: its
    /// progress drives the glow behind the empty slot (`previewGlow`), so the light
    /// changes during the swap rather than going out with the picture.
    var swapFlight: SwitchFlight?
    /// The flying picture is over the hero slot: the hero's words may cut. Set by the
    /// swap's timer in `HomeView.switchTo`, six tenths into the flight's run.
    var covered = false
    /// The card on its way out, drawn as a drawing only: it measures nothing and reports
    /// no geometry.
    var ghost = false
    @AppStorage("henge.cpus") private var cpus = 3 // see MacSettingsView: 3 keeps the host a core
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    /// The palette on show while a swap blends: the incoming Mac's accent rides this
    /// environment in over the flight, so the Start button recolours with the words —
    /// never only once the flight has landed and the task measures it.
    @Environment(\.deskAccent) private var deskAccentValue

        @State private var confirmFresh = false

    /// When it was paused, if it was (InstantResume).
    private var pausedAt: Date? { InstantResume.hasSave(for: mac) ? InstantResume.savedAt(for: mac) ?? Date() : nil }

    var body: some View {
        VStack(spacing: 0) {
            NavigationLink(value: mac) {
                VStack(spacing: 0) {
                    preview
                    // The title and version cut in instantly, at full strength, in
                    // the frame the flying picture starts covering the hero slot —
                    // while `leaving` is held the words below still read the leaving
                    // Mac, so the new ones are never there before the picture, and
                    // never faded in.
                    nameRow(leaving ?? mac)
                    .padding(.top, 15)
                    .padding(.horizontal, 5)
                    summaryLine(leaving ?? mac)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(.horizontal, 5)
                    .padding(.top, 3)
                }
            }
            .buttonStyle(.plain)
            VStack(spacing: 0) {
                if let pausedAt {
                    TimelineView(.periodic(from: .now, by: 30)) { _ in
                        Label("Paused \(pausedAt.formatted(.relative(presentation: .named)))", systemImage: "pause.circle.fill")
                            .font(.system(size: 15, weight: .medium))
                            .foregroundStyle(deskAccentValue.accentLight)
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
                    .buttonStyle(DeskButtonStyle(corner: 16, accent: deskAccentValue.accent,
                                                 accentLight: deskAccentValue.accentLight))
                    .padding(.top, 15)
                    if pausedAt != nil {
                        Button("Start Up Fresh Instead") { confirmFresh = true }
                            .font(.system(size: 15, weight: .semibold))
                            .foregroundStyle(deskAccentValue.accentLight)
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
                        .buttonStyle(DeskButtonStyle(corner: 16, accent: deskAccentValue.accent,
                                                     accentLight: deskAccentValue.accentLight))
                        .padding(.top, 15)
                }
            }
        }
        .padding(14)
        .deskCard(radius: 30)
    }

    /// One Mac's title row, as the hero draws it: name and the chevron into its settings.
    private func nameRow(_ mac: VirtualMac) -> some View {
        HStack {
            Text(mac.name)
                .font(.system(.title2, design: .rounded, weight: .bold))
                .foregroundStyle(Desk.text).lineLimit(1)
            Spacer()
            Image(systemName: "chevron.right").font(.system(size: 13, weight: .semibold)).foregroundStyle(Desk.faint)
        }
    }

    /// One Mac's summary line under the title: its macOS version and RAM, and the CPU count
    /// the hero is started with.
    private func summaryLine(_ mac: VirtualMac) -> some View {
        Text("\(mac.summary) · \(cpus) CPUs")
            .font(.system(size: 15))
            .foregroundStyle(Desk.dim)
            .lineLimit(1)
    }

    @ViewBuilder private var preview: some View {
        if pictureHidden || zoomingID == mac.id {
            // A flying copy has the picture: this slot holds the card's shape, empty — but
            // not bare. The screen's own light stays behind it for the whole flight (here,
            // and as the picture flies, the pictures are carried by the overlay alone):
            // at rest it is this Mac's tagged glow; mid-swap it blends between the two
            // Macs' tagged glows on the flight's progress, so the light never goes out
            // while the swap runs and never jumps at its end either.
            RoundedRectangle(cornerRadius: 18, style: .continuous)
                .fill(Desk.raised.opacity(0.5))
                .aspectRatio(mac.aspect, contentMode: .fit)
                .background {
                    let average = previewGlow
                    if !DeskGlow.throwsNoLight(average) {
                        RoundedRectangle(cornerRadius: 26, style: .continuous)
                            .fill(average.opacity(0.2))
                            .blur(radius: 52)
                            .padding(-24)
                    }
                }
        } else {
            previewPicture
        }
    }

    /// The light behind an empty preview slot: this Mac's own tagged glow at rest, blended
    /// toward the incoming Mac's over a swap flight. Both ends are per-Mac tags, known
    /// before the flight starts, so the glow changes *during* the swap — never measured
    /// at its end and never simply gone while the pictures fly.
    private var previewGlow: Color {
        if let flight = swapFlight {
            return Desk.blendGlow(DeskGlow.shared.color(for: flight.from),
                                  DeskGlow.shared.color(for: flight.to),
                                  t: flight.swapProgress)
        }
        return DeskGlow.shared.color(for: mac)
    }

    private var previewPicture: some View {
        let image = UIImage(contentsOfFile: MacPreview.file(for: mac).path)
        // This Mac's own light, tagged to it: the hero's glow is its screen's, known before
        // anything is drawn (and before a swap's flight), not the app's last recorded glow.
        let average = DeskGlow.shared.color(for: mac)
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
        // preference): the same picture at the same corner radius, nothing re-laid out.
        .background {
            GeometryReader { proxy in
                Color.clear.preference(key: PreviewFrameKey.self,
                                       value: [mac.id: proxy.frame(in: .global)])
            }
        }
        .background {
            // Where the hero picture sits, for a swap: the outgoing picture shrinks back
            // from exactly this rectangle.
            GeometryReader { proxy in
                Color.clear.preference(key: SwitchFrameKey.self,
                                       value: [mac.id: proxy.frame(in: .global)])
            }
        }
        .accessibilityHidden(true)
        .task(id: "\(mac.id)-\(previewStamp)-\(pictureHidden)") {
            // Record this Mac's light, so every page and the next opening take its hue —
            // keyed on the picture's own stamp, so a new frame a session saved is measured
            // too. While a swap is in flight the picture is hidden and this card does not
            // run (the slot stands empty behind the flying copy): a swap tags the incoming
            // Mac's glow at the tap and records it as the flight lands (`switchTo`), so by
            // the time the picture is drawn again the recorded glow is already this Mac's
            // and `set` is a no-op — nothing animates a second time at the flight's end.
            guard !ghost, !pictureHidden else { return }
            DeskGlow.shared.set(DeskGlow.shared.color(for: mac))
        }
    }

    /// When the preview picture was last written: a session saving a new frame changes it,
    /// and that is what the glow's task watches.
    private var previewStamp: TimeInterval { MacPreview.stamp(for: mac) }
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

/// Where the hero picture and each list row's picture sit in the window, for the swap
/// flight between them. Keyed per Mac, as the start's frames are.
private struct SwitchFrameKey: PreferenceKey {
    static var defaultValue: [UUID: CGRect] = [:]
    static func reduce(value: inout [UUID: CGRect], nextValue: () -> [UUID: CGRect]) {
        value.merge(nextValue()) { _, new in new }
    }
}

/// One hero swap in flight: the incoming Mac's picture rising out of its row, the
/// outgoing one's sinking back into its row. Its rectangles are the hero picture's and
/// the row picture's as they stood at the tap.
private struct SwitchFlight {
    let from: VirtualMac
    let to: VirtualMac
    let heroFrom: CGRect
    let heroTo: CGRect
    let rowFrom: CGRect
    let rowTo: CGRect
    let incomingImage: UIImage?
    let outgoingImage: UIImage?
    /// Set when the flight is actually running: a frame after it is drawn, so the flying
    /// pictures start exactly on the rectangles they replace.
    var flying = false
    /// How far the accent and the minimized titles have travelled from the leaving Mac
    /// to the incoming one, 0 at the tap, 1 at the landing: set with `flying`, on the
    /// flight's own animation, so the version, the row titles and the palette change
    /// with the pictures. (The hero's own title cuts in with no fade, so it needs no
    /// progress of its own.)
    var swapProgress = 0.0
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
