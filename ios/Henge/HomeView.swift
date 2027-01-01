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
    /// The Start button's finger: true while it is down on the button, false when it leaves.
    /// The root gives the preview's bounce inward while it is held, so the zoom scales up
    /// from the bottom of it the moment the finger lifts.
    let press: (VirtualMac, Bool) -> Void
    /// The Mac a session is running: its hero slot holds empty for the while. A flight's own
    /// slot is the `HeroPreview`'s to read from `BootFlight` itself — this was
    /// `BootFlight.shared.mac?.id ?? running?.id`, read only when the root's state changed,
    /// and it stayed at the Mac's id after the flight cleared at a close: the slot stood
    /// empty until a scroll redrew the root.
    let zoomingID: UUID?
    @Binding var tab: RootView.Tab
    /// Bumped when the Macs pill is pressed while this tab is on: the stack pops to its top
    /// and the page scrolls up to its title.
    let popToken: Int
    /// Kept current with whether this stack sits on a pushed page: the root's scroll edge
    /// stands down while it is, so the pushed page's back button is never under it.
    @Binding var pushed: Bool
    /// The window's own top safe inset, measured by the root outside the navigation
    /// stacks: the pushed page's bar lives in this stack and its inset belongs to it, so
    /// this page pins its top against the constant one instead — a pushed page's bar
    /// appearing and leaving must never shift this page's content under the transition.
    let safeTop: CGFloat
    /// The top inset the page lays its content with: the root's measurement, or — while
    /// that is still unset, the first frames of a launch — the key window's own, read
    /// here. A zero in its place is the status bar's height the top spacing loses, and
    /// the content sat high through the JIT screen before settling into place.
    private var topInset: CGFloat {
        safeTop > 0 ? safeTop : (UIApplication.shared.connectedScenes
            .compactMap { ($0 as? UIWindowScene)?.keyWindow }
            .first?.safeAreaInsets.top ?? 0)
    }
    @State private var picking = false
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
    /// The Mac whose name and summary the hero card reads while a swap covers them: held
    /// on the leaving Mac at the tap, cut to the incoming one while the flying pictures
    /// are across the words — the change is never there to be seen — and let go at the
    /// landing. Nil at rest. (A progress threshold cannot do this: `swapProgress` jumps
    /// from 0 to 1 in state, so a "past 0.6" read is true from the flight's first frame.)
    @State private var heroWords: VirtualMac?
    /// Where each minimised row's picture and the hero picture sit in the window, read off
    /// the views themselves for the swap: the flight is drawn between those rectangles.
    /// Two dicts, not one: a Mac's row slot and its hero slot are different rectangles, and
    /// a Mac moves from one to the other on every swap — one dict per key would keep the
    /// wider hero rect for a Mac now in the list, and the next flight would measure
    /// hero→hero, with nothing to travel. Kept in a box, not state: the preferences land
    /// here on every scroll frame, and only the swap reads them (`switchTo`) when it is
    /// asked for — state copies re-ran the whole page for every frame of a scroll to keep
    /// themselves current.
    @State private var swapStore = SwapFrameStore()
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    /// The Mac on show: the one picked, or the one used last. The card takes the incoming
    /// Mac on the tap frame itself — its words wait for the pictures to cover them
    /// (`heroWords`), but its slot takes the incoming Mac's shape at once, so the page and
    /// the rows below it settle at their new height before the flight's rectangles are
    /// measured (the flight starts 40 ms later), and nothing changes shape mid-flight.
    private var mac: VirtualMac? {
        if let chosen, let mac = machines.all.first(where: { $0.id == chosen }) { return mac }
        return machines.all.max { ($0.lastUsed ?? $0.added) < ($1.lastUsed ?? $1.added) }
    }

    /// The Mac the list under the hero leaves out: the incoming one from the tap frame
    /// on, so the rows change places on the frame the swap starts. The row taking the
    /// outgoing Mac's picture is then drawn a frame before the flight runs, at progress
    /// 0 — blurred — and blurs in with the flight. A row that first appeared with the
    /// progress already at 1 could never be seen to resolve.
    private var listLead: VirtualMac? {
        if let chosen, let picked = machines.all.first(where: { $0.id == chosen }) { return picked }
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
                        HomeHeader(jitReady: jit.ready)
                        notices
                        if let mac {
                            // Another Mac takes the hero in one move rather than popping:
                            // the incoming Mac's picture flies out of its row up into the
                            // hero slot while the outgoing one shrinks back into its row.
                            // The hero's words cut over unseen, while the flying pictures
                            // are across them (see `heroWords`).
                            // The settled page only takes over once the flying pictures land.
                            VStack(spacing: 0) {
                                hero(mac)
                                    .padding(.bottom, 14)
                                HStack(spacing: 10) {
                                    FactTile(title: "Disk", value: ByteText.floored(machines.bytesUsed(for: mac)))
                                    FactTile(title: "Last used", value: mac.lastUsedText)
                                }
                                .padding(.bottom, 14)
                                others(besides: listLead ?? mac)
                            }
                            // While the pictures fly, the page is the settled one underneath
                            // them, and a cancelled animation there must not freeze a frame:
                            // the pictures and the hero's words carry the swap on state
                            // (`flying`, `swapProgress`), so an update landing mid-flight
                            // only snaps to the settled page. The minimized row's title
                            // needs its animation to survive this transaction — it blurs in
                            // on the flight's progress — so it carries its own, set in the
                            // same transaction as the flight (`switchTo`): the modifier
                            // restores it only if a surrounding transaction cancelled it,
                            // and only mid-flight. (The hero's words take no part in the
                            // flight's progress: they are cut over in one frame, under the
                            // pictures, so there is nothing to animate.)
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
                            // The Start button's press is the other exception, and the one
                            // that was missing: the hero's picture gives inward on the
                            // flight's bounce (`BootFlight`), and this cancelled transaction
                            // snapped it to its giving size in the frame the press began —
                            // it teleported rather than scaling along the button. The bounce's
                            // own ease is put back while a press or a flight holds the
                            // picture (the press's give, a close's bounce); the bounce ramps
                            // at 1 at rest, so nothing else here is animated.
                            .transaction { swap in
                                if swap.animation == nil,
                                   BootFlight.shared.pressed != nil || BootFlight.shared.mac != nil {
                                    swap.animation = reduceMotion ? nil : DeskMotion.give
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
                    // The page's own top, from the window's constant safe inset: the bar a
                    // pushed page carries would otherwise add its inset to this page's
                    // scroll as it appears and leaves, shifting the content — the Start
                    // button with it — under the transition. Ignoring the container's top
                    // and padding by the constant keeps every rest place where it was.
                    .padding(.top, topInset + Desk.pageTop)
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
                .coordinateSpace(name: "page scroll")
                .deskPage()
                // The pushed page's bar inset must not reach this page's scroll: the top
                // comes from the constant the root measured instead (see the content's
                // padding), so opening or leaving a pushed page shifts nothing here.
                .ignoresSafeArea(.container, edges: .top)
                // A swap plays out over this page, in window space: the flying pictures
                // sit above everything else on it, moving on their own rectangles.
                .overlay(alignment: .topLeading) { switchOverlay }
                .allowsHitTesting(flying == nil)
                // The bar would only ever be an empty slab over the title when this scrolls.
                .deskBarless()
                .navigationDestination(for: VirtualMac.self) { mac in
                    MacSettingsView(mac: mac)
                        // The tab is no longer sitting on a pushed page as the pop
                        // starts, so its title comes back with it instead of appearing
                        // only once the transition has settled.
                        .background { PageLeaving { if pushed { pushed = false } } }
                }
                .onPreferenceChange(HeroSwitchFrameKey.self) { frames in
                    for (id, frame) in frames where frame.width > 0 { swapStore.hero[id] = frame }
                }
                .onPreferenceChange(RowSwitchFrameKey.self) { frames in
                    for (id, frame) in frames where frame.width > 0 {
                        // A row shrinks under the hand (`MinimizedMacStyle`'s press), and
                        // that shrunken rect must never become a flight's target: the
                        // press ends as the swap starts, the row's grey slot springs back
                        // to full size, and the outgoing picture would land on the small
                        // rect, off the slot that moved back under it. The picture slot's
                        // width is fixed (44 points), so a narrower frame is only ever the
                        // press; the last full-size rect, from the same place, is kept.
                        if let kept = swapStore.row[id], frame.width < kept.width - 0.5 { continue }
                        swapStore.row[id] = frame
                        // A swap before its flight `flying` is set, 40 ms in: the incoming
                        // picture leaves from the row of the Mac pressed, which the swap turns
                        // into the hero — but the outgoing picture lands in the row just born
                        // for *this* Mac, and the rows change places at the tap (`listLead`).
                        // This measure is that row's, the only one there is.
                        if var flight = flying, !flight.flying, flight.from.id == id {
                            flight.rowTo = CGRect(x: frame.minX, y: frame.minY,
                                                  width: 44, height: PreviewBezel.height(for: 44, aspect: flight.from.aspect))
                            flying = flight
                        }
                    }
                }
                .onChange(of: popToken) { _ in
                    // The pill of the page already on: back to the top of the stack, and up to
                    // the page's title, as pressing a tab does in iOS.
                    path = NavigationPath()
                    withAnimation(reduceMotion ? nil : DeskMotion.panel) {
                        proxy.scrollTo(Self.top, anchor: .top)
                    }
                }
                .onChange(of: path.count) { pushed = $0 > 0 }
                .fileImporter(isPresented: $picking, allowedContentTypes: [.folder]) { result in
                    if case let .success(url) = result { machines.importFolder(url) }
                }
            }
        }
    }

    /// The page's own top, for the scrolls the pills ask for.
    private static let top = "home top"

    /// The start's way in: straight to the root, which flies the picture from where it is
    /// in the window — the hero picture's own rectangle, wherever the page currently sits.
    /// No scroll to the top first: the page used to come up to its title before the picture
    /// left, so a start read as a scroll and then a flight, and the picture only ever left
    /// from under the pill.
    private func beginStart(_ mac: VirtualMac) {
        start(mac)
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
            DeskHeading("Other Macs", symbol: "laptopcomputer")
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
                                // still waiting to land) reads as a slot, not a gap. Full
                                // `Desk.raised`: at 0.75 it read as barely there at all.
                                RoundedRectangle(cornerRadius: 5, style: .continuous)
                                    .fill(Desk.raised)
                                    .frame(width: 44, height: PreviewBezel.height(for: 44, aspect: other.aspect))
                                // The row's own picture, as it is at rest: the grey slot
                                // behind it only shows while this Mac's picture is away
                                // flying (see `rowPicture`).
                                rowPicture(other)
                            }
                            .background {
                                GeometryReader { proxy in
                                    Color.clear.preference(key: RowSwitchFrameKey.self,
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
                    .buttonStyle(MinimizedMacStyle(top: other.id == rest.first?.id,
                                               bottom: other.id == rest.last?.id))
                    // No transition on the row. A transition covers the row's whole
                    // subtree, so the `deskTitle` one that sat here blurred the row's
                    // *picture* along with its words — and a picture is exactly what a
                    // row is. The words carry their own blur (`rowTitle`/`rowSummary`,
                    // driven by the flight's progress and animated on the flight's own
                    // curve by the modifier), which is the only part of a row that should
                    // move; the picture, the slot and the chevron simply arrive.
                    // Each row brings its own card surface and outline (`MinimizedMacStyle`),
                    // so the whole row — corner radius and hairline with it — gives way under
                    // the hand instead of standing on a card that cannot; the shapes meet at
                    // their square edges between rows, and the outer corners round the top and
                    // bottom rows.
                }
            }
        }
    }

    /// A row's name, blurred in with the swap like a page title.
    private func rowTitle(_ mac: VirtualMac, progress: Double) -> some View {
        Text(mac.name)
            .font(.system(size: 16, weight: .medium))
            .foregroundStyle(Desk.text)
            .deskTitleBlur(progress: progress)
            // The curve itself comes from the modifier (`.animation(_:value:)` on the
            // progress, the flight's own); this puts it back where the settled page's
            // cancelled transaction (see `rowTitleProgress`) reaches the text first.
            .transaction { swap in
                if swap.animation == nil, rowTitleFlying(mac) {
                    swap.animation = reduceMotion ? nil : DeskMotion.switchFly
                }
            }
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
    }

    /// How far a row's title has resolved: 1 at rest; while a swap flies, the flight's
    /// progress for the Mac taking the hero (its row's words are the incoming ones) and
    /// for the Mac leaving it (its row now holds the outgoing picture, arriving as the
    /// flight lands); 1 for every other row, whose words never changed.
    ///
    /// Mid-flight this is `swapProgress` itself, and it must be *seen to move*: the
    /// settled page runs under `.transaction { $0.animation = nil }`, which reaches the
    /// words where this progress is read. The modifier carries the flight's curve itself
    /// (`.animation(_:value:)` on the progress) and each text restores the same curve
    /// under a cancelled transaction, so the run is animated from both sides.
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
            if landed { switchPicture(mac, image: flight.outgoingImage, width: 44, height: PreviewBezel.height(for: 44, aspect: mac.aspect)) }
        } else if let flight = flying, flight.to.id == mac.id {
            if !flight.flying { switchPicture(mac, image: flight.incomingImage, width: 44, height: PreviewBezel.height(for: 44, aspect: mac.aspect)) }
        } else {
            switchPicture(mac, image: MacPreview.image(for: mac),
                          width: 44, height: PreviewBezel.height(for: 44, aspect: mac.aspect))
        }
    }

    /// One Mac handing the hero to another: the incoming Mac's picture flies out of its
    /// row up into the hero slot, covering the outgoing one as it lands; the outgoing
    /// picture shrinks down the page into the row it now owns. The hero's words stay the
    /// leaving Mac's until the pictures are across them, then cut over in one frame
    /// (`heroWords`) — never before the cover, never after it, never faded. The palette
    /// blends between the two Macs' tagged glows on the flight's progress
    /// (`deskAccentNow`), and the minimized row's title blurs in like a page title
    /// (`rowTitleProgress`) — all known before the flight starts, so nothing is measured
    /// at its end. Only the two already-loaded pictures move in the overlay, which is
    /// what keeps the swap at the display's speed. Everything is state, so an update
    /// landing mid-flight can only snap to the settled page, never freeze halfway.
    private func switchTo(_ other: VirtualMac) {
        guard let shown = mac, shown.id != other.id else { return }
        guard !reduceMotion, let hero = swapStore.hero[shown.id],
              let row = swapStore.row[other.id], hero.width > 0, row.width > 0 else {
            flying = nil
            landed = false
            heroWords = nil
            chosen = other.id
            return
        }
        // Tag the incoming Mac's glow at the tap: measured now, from its own saved picture,
        // so the accent blend below can start with the flight instead of waiting for the
        // hero's task to measure the new Mac once it has landed. It is *not* recorded as
        // the app's accent here — that is what the blend is for, and recording it now
        // would jump the palette to the new Mac before the flight had moved.
        _ = DeskGlow.shared.color(for: other)
        // The hero slot the incoming picture lands in: the same slot, its height the
        // incoming Mac's own (`other.aspect`), so the picture lands on the hero it becomes
        // rather than on the leaving Mac's shape. The card already takes that shape on this
        // tap frame (`mac`), and the rows below it change places too, so the page settles at
        // its new height before the flight runs. The row the incoming picture starts from is
        // the pressed Mac's, and the row the outgoing picture lands in is the one born for
        // `shown` at the tap — measured again before the flight runs, below.
        let heroTo = CGRect(x: hero.minX, y: hero.minY,
                            width: hero.width, height: PreviewBezel.height(for: hero.width, aspect: other.aspect))
        let flight = SwitchFlight(
            from: shown, to: other,
            heroFrom: hero, heroTo: heroTo,
            rowFrom: row, rowTo: swapStore.row[shown.id] ?? row,
            incomingImage: MacPreview.image(for: other),
            outgoingImage: MacPreview.image(for: shown))
        flying = flight
        landed = false
        heroWords = shown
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
            // The page and its rows settled at the incoming Mac's shape on the tap frame:
            // read the row born for the leaving Mac as it is drawn now, and the hero slot
            // at the incoming Mac's own height, so the pictures fly to the places they will
            // land on — the tap's own measures were taken against the leaving Mac's shape,
            // and a swap across two shapes would land them a page away, only to jump when
            // the flight cleared. Set before the flight's flag flips, so the animation
            // still runs once, to these targets.
            if let settled = swapStore.row[shown.id] {
                flying?.rowTo = CGRect(x: settled.minX, y: settled.minY,
                                       width: 44, height: PreviewBezel.height(for: 44, aspect: shown.aspect))
            }
            flying?.heroTo = CGRect(x: hero.minX, y: hero.minY,
                                    width: hero.width, height: PreviewBezel.height(for: hero.width, aspect: other.aspect))
            withAnimation(DeskMotion.switchFly) {
                flying?.flying = true
                flying?.swapProgress = 1
            }
        }
        Task { @MainActor in
            // The hero's words cut over while the flying pictures are across them. The
            // flight's curve is fast at the start: the pictures cover the words from
            // about half of the travel to about 85% of it, 0.17 s to 0.27 s into the
            // 0.55 s flight, and the pictures hold their rest places for the first
            // 0.04 s — so from the tap the cover runs 0.21 s to 0.31 s, and 0.25 s sits
            // inside it. No animation and no fade: under the pictures, the new words are
            // simply there, and never before or after it.
            try? await Task.sleep(nanoseconds: 250_000_000)
            guard flying?.to.id == other.id else { return }
            heroWords = other
        }
        Task { @MainActor in
            try? await Task.sleep(nanoseconds: 600_000_000)
            guard flying?.to.id == other.id else { return }
            landed = true
            heroWords = nil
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
                let heroFrom = flight.heroFrom.offsetBy(dx: -origin.x, dy: -origin.y)
                let heroTo = flight.heroTo.offsetBy(dx: -origin.x, dy: -origin.y)
                let rowFrom = flight.rowFrom.offsetBy(dx: -origin.x, dy: -origin.y)
                let rowTo = flight.rowTo.offsetBy(dx: -origin.x, dy: -origin.y)
                ZStack(alignment: .topLeading) {
                    if !landed {
                        switchPictureBody(flight.from, image: flight.outgoingImage, heroSize: true)
                            .modifier(SwitchTravel(t: flight.flying ? 1 : 0,
                                                   from: heroFrom, to: rowTo,
                                                   glow: DeskGlow.shared.color(for: flight.from)))
                            .accessibilityHidden(true)
                    }
                    switchPictureBody(flight.to, image: flight.incomingImage, heroSize: true)
                        .modifier(SwitchTravel(t: flight.flying ? 1 : 0,
                                               from: rowFrom, to: heroTo,
                                               glow: DeskGlow.shared.color(for: flight.to)))
                        .accessibilityHidden(true)
                }
                .allowsHitTesting(false)
                // The flight's own curve, carried by the flag itself: the pictures' run
                // takes its animation from whatever transaction the flip rides, and any
                // stripped or coalesced one around the tap must not be able to take it —
                // the same insurance the start's flying copy carries
                // (`.animation(_:value:)` on `zoomOut`, HengeApp). The flag flips once per
                // flight, so this fires for the flight alone; the landing's copy handoff
                // (`landed`, 600 ms in) stays unanimated, as the seamless swap it is.
                // The pictures' rectangles, corners and bands are all worked out from `t`
                // (`SwitchTravel`) rather than animated frame by frame: a frame animating
                // its size and a GeometryReader reading its landing width made the incoming
                // picture wear the hero's band for a frame, too thick on the row, until it
                // moved.
                .animation(reduceMotion ? nil : DeskMotion.switchFly, value: flight.flying)
            }
        }
    }

    /// What the hero reads while a swap is in flight: the card takes the incoming Mac on
    /// the tap frame, so its shape and the rows below it settle before the flight runs,
    /// but its words stay the leaving Mac's (`heroWords`) until the flying pictures are
    /// over them, then cut over unseen. No fade, and never before or after that cover.
    @ViewBuilder private func hero(_ mac: VirtualMac) -> some View {
        MacHero(mac: mac, zoomingID: zoomingID,
                jitReady: jit.ready, start: { beginStart(mac) },
                press: { down in press(mac, down) },
                turnOnJIT: { jit.enable() },
                jitNote: jit.ready ? nil : (JITBootstrap.lastFailure ?? jit.automaticDescription),
                pictureHidden: flying != nil,
                words: heroWords)
            // A card per Mac, with an identity transition: the one taking the hero is
            // drawn already as the hero, so the card is in place on the tap frame, and
            // only its words wait for the pictures to cover them.
            .id(mac.id)
            .transition(.identity)
    }

    /// A Mac's picture at a size, with the row's own corners or the hero's, as it flies: the
    /// picture is the screen inside the frame's bezel, scaled to the inner size and clipped
    /// to the inner corner — its whole face kept inside the thick bezel, the hairline round
    /// the outer edge, and the frame's own outline and corner the device's.
    private func switchPicture(_ mac: VirtualMac, image: UIImage?, width: CGFloat, height: CGFloat) -> some View {
        let band = PreviewBezel.width(for: width)
        let innerCorner = max(PreviewBezel.corner(for: width) - band, 0)
        return ZStack {
            Color.black
            switchPictureBody(mac, image: image, heroSize: width > 100)
                .frame(width: max(width - 2 * band, 0), height: max(height - 2 * band, 0))
                .clipShape(RoundedRectangle(cornerRadius: innerCorner, style: .continuous))
        }
        .frame(width: width, height: height)
        // The device's own corner at this frame's width, and the black band inside it: the row
        // thumbnail, the picture flying between a row and the hero, and the hero at rest all wear
        // the one shape, and its corner is the device's at whatever size they are drawn. The band
        // and inner corner come from the frame's own size here, not a GeometryReader: measured off
        // the proposed target it would be the hero's width for a frame while this picture was still
        // the row's, a band far too thick until the frame moved.
        .clipShape(PreviewShape())
        .overlay(PreviewShape().strokeBorder(Color.black, lineWidth: band))
        .overlay(PreviewShape().strokeBorder(Desk.hairline, lineWidth: 0.5))
        .accessibilityHidden(true)
    }

    /// The picture alone, without its frame or bezel: the grey slot behind, and the image (or the
    /// placeholder symbol when a picture has none).
    @ViewBuilder private func switchPictureBody(_ mac: VirtualMac, image: UIImage?, heroSize: Bool) -> some View {
        ZStack {
            Desk.raised.opacity(0.5)
            if let image {
                Image(uiImage: image).resizable().scaledToFill()
            } else {
                Image(systemName: "macwindow.on.rectangle")
                    .font(.system(size: heroSize ? 46 : 15, weight: .light))
                    .foregroundStyle(Desk.faint)
            }
        }
    }
}

/// One picture of a swap in flight: its rectangle, band, inner corner and outline travel
/// together on the flight's own progress `t` — from the rectangle it leaves, to the one it lands
/// in — so the bezel is always the share of the size it is drawn at, never worked out from the
/// landing width a frame early. The outgoing picture travels from the hero to its row, the
/// incoming one from its row to the hero; `from` and `to` are in the overlay's own space.
private struct SwitchTravel: ViewModifier, Animatable {
    var t: Double
    let from: CGRect
    let to: CGRect
    /// The light this picture's Mac throws, tagging the screen it last showed: the glow
    /// behind the picture is its own, so it travels with the picture rather than the empty
    /// hero slot holding a light while the preview is away.
    let glow: Color

    var animatableData: Double {
        get { t }
        set { t = newValue }
    }

    func body(content: Content) -> some View {
        let k = CGFloat(t)
        let width = from.width + (to.width - from.width) * k
        let height = from.height + (to.height - from.height) * k
        let x = from.minX + (to.minX - from.minX) * k
        let y = from.minY + (to.minY - from.minY) * k
        let band = PreviewBezel.width(for: width)
        let innerCorner = max(PreviewBezel.corner(for: width) - band, 0)
        // The glow keeps its spread proportional to the picture's width, as the hero's
        // does at its own: at the row it is a whisper, and it grows as the picture flies
        // in to the hero.
        let glowScale = PreviewBezel.glowScale(for: width)
        return ZStack {
            Color.black
            content
                .frame(width: max(width - 2 * band, 0), height: max(height - 2 * band, 0))
                .clipShape(RoundedRectangle(cornerRadius: innerCorner, style: .continuous))
        }
        .frame(width: width, height: height)
        .clipShape(PreviewShape())
        .overlay(PreviewShape().strokeBorder(Color.black, lineWidth: band))
        .overlay(PreviewShape().strokeBorder(Desk.hairline, lineWidth: 0.5))
        .background {
            if !DeskGlow.throwsNoLight(glow) {
                RoundedRectangle(cornerRadius: 26, style: .continuous)
                    .fill(glow.opacity(0.2))
                    .blur(radius: 52 * glowScale)
                    .padding(-24 * glowScale)
            }
        }
        .offset(x: x, y: y)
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
    /// The Mac a session is running: the slot holds its shape.
    let zoomingID: UUID?
    let jitReady: Bool
    let start: () -> Void
    /// The Start button's finger, down and up: passed to the button's style, which tells
    /// the root as the press changes.
    let press: (Bool) -> Void
    let turnOnJIT: () -> Void
    let jitNote: String?
    /// The card's picture is being carried by a flying copy (a hero swap, or a start):
    /// the slot holds its shape, empty.
    var pictureHidden = false
    /// The Mac whose words this card reads while a swap covers them, handed down by
    /// `HomeView` (`heroWords`): the leaving Mac's until the flying pictures are over the
    /// words, then the incoming one's, cut over in one frame with the pictures across it.
    /// It cannot be a reading of the flight itself: the flight's lifetime is the whole
    /// swap (and its progress is state, at its end value the moment the flight runs), so
    /// either one cuts the words at the landing, where nothing covers them, or at the
    /// tap, while the picture is still down in its row. Nil at rest and at the landing.
    var words: VirtualMac?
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
                    // The words cut over in one frame, never faded: while `words`
                    // holds the leaving Mac they are his, and they become the new
                    // Mac's only in the frame the flying pictures are across them.
                    nameRow(words ?? mac)
                    .padding(.top, 15)
                    .padding(.horizontal, 5)
                    summaryLine(words ?? mac)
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
                                                 accentLight: deskAccentValue.accentLight, press: press))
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
        // The card's top corner, concentric with the picture it holds: read off the card's own
        // width as it lays out (`deskCard(topInset:)`), the picture's own corner plus the 14
        // points of padding — so a window resized under Stage Manager keeps the two matched.
        // Only the top; its bottom keeps the list card's own radius.
        .deskCard(topInset: 14, bottom: 30)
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

    private var preview: some View {
        HeroPreview(mac: mac, pictureHidden: pictureHidden,
                    zoomingID: zoomingID, ghost: ghost)
    }
}

/// The hero slot's picture — or its empty shape while a flying copy has the picture: a swap's
/// flying picture, or a start's (or close's) copy between the hero and the screen. It watches
/// `BootFlight.shared` itself, so the slot follows the flight without the root re-rendering:
/// the root's `zoomingID` was read only when its own state changed, so the slot stayed empty
/// from the end of a close until a scroll redrew the root. It holds no button, so its updates
/// under a pressed Start button rebuild nothing the button's action needs.
///
/// The picture gives inward on the flight's bounce: the Start button's press holds the hero's
/// own picture, not the flying copy (`BootFlight.pressed`), and the picture gives with the
/// copy that is held over it — the two stay one picture at the press, never the copy's bezel
/// drawn over the picture's own. The bounce is 1 whenever no copy is held (the zoom's own
/// rise brings it back), so the picture only gives for a press, and on a close's bounce at
/// the end the copy gives with it. The bounce's curve is carried on the change itself
/// (`.animation(_:value:)`, the give every bounce takes now), so a press scales along the
/// finger even where the settled page's cancelled transaction reaches first.
private struct HeroPreview: View {
    let mac: VirtualMac
    /// The card's picture is being carried by a flying copy (a hero swap, or a start):
    /// the slot holds its shape, empty.
    let pictureHidden: Bool
    /// The Mac a session is running, from the root: the slot holds its shape.
    let zoomingID: UUID?
    /// The card on its way out, drawn as a drawing only: it measures nothing and reports
    /// no geometry.
    let ghost: Bool
    @ObservedObject private var flight = BootFlight.shared
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        // The flight's own Mac is the truth about whether a copy holds the picture: the
        // root's zoom flag, passed down as a property, could lag the flight by a render
        // pass and leave the hero's picture drawn under the flying copy — two bezels at
        // different scales.
        if pictureHidden || zoomingID == mac.id || flight.mac?.id == mac.id {
            slot
        } else {
            previewPicture
                .scaleEffect(flight.bounce, anchor: .center)
                // The bounce's curve is carried here, on the change itself: the press's
                // give, the lift's rise and a close's bounce are one ease-out now, and a
                // curve riding only the surrounding transaction was stripped by the
                // settled page's cancelled one — the picture snapped instead of giving.
                .animation(reduceMotion ? nil : DeskMotion.give, value: flight.bounce)
                // The copy leaves from the slot's own rectangle, never from the bounce: the
                // frame a preference inside the scale reports is the giving picture's, and
                // the copy would start smaller than the picture it takes the place of.
                .background {
                    GeometryReader { proxy in
                        Color.clear.preference(key: PreviewFrameKey.self,
                                               value: [mac.id: proxy.frame(in: .global)])
                    }
                }
        }
    }

    /// A flying copy has the picture: this slot holds the card's shape, empty — and bare. The
    /// screen's own light now flies with the picture itself (the swap's pictures and the
    /// start's zoom each bring it, in `SwitchTravel` and `BootZoom`), so this empty slot
    /// does not stand in place glowing while the picture is away and wait for the preview to
    /// come back with the light. The slot itself is `Desk.raised` at 0.75: at half strength
    /// it read as barely there at all.
    private var slot: some View {
        PreviewShape()
            .fill(Desk.raised.opacity(0.75))
            .aspectRatio(PreviewBezel.outerAspect(for: mac.aspect), contentMode: .fit)
            // The slot keeps reporting its rectangle with no picture in it: the close's
            // flight lands on where the hero is now, not where it was when the start left —
            // a page re-laid or the window resized through the session left the frame read
            // at the start stale, and the picture landed beside the slot. The reading is the
            // slot's, the same shape the picture fills.
            .background {
                GeometryReader { proxy in
                    Color.clear.preference(key: PreviewFrameKey.self,
                                           value: [mac.id: proxy.frame(in: .global)])
                }
            }
    }

    private var previewPicture: some View {
        let image = MacPreview.image(for: mac)
        // This Mac's own light, tagged to it: the hero's glow is its screen's, known before
        // anything is drawn (and before a swap's flight), not the app's last recorded glow.
        let average = DeskGlow.shared.color(for: mac)
        // The slot's shape, not the picture's: a frame saved before the Screen card changed
        // the Mac's shape fills this slot, and left to size the hero it pushed the card past
        // the section when the old shape overflowed the new one.
        return Color.clear
            .aspectRatio(PreviewBezel.outerAspect(for: mac.aspect), contentMode: .fit)
            .overlay {
                GeometryReader { proxy in
                    let width = proxy.size.width, height = proxy.size.height
                    let band = PreviewBezel.width(for: width)
                    let innerCorner = max(PreviewBezel.corner(for: width) - band, 0)
                    ZStack {
                        Color.black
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
                        .frame(width: width - 2 * band, height: height - 2 * band)
                        .clipShape(RoundedRectangle(cornerRadius: innerCorner, style: .continuous))
                    }
                }
            }
        .clipShape(PreviewShape())
        // The device's own black bezel inside the frame, the way the screen sits in the
        // device this page is on; the hairline round the outer edge still marks the frame's
        // rim against the card, never through the bezel's middle.
        .previewBezel()
        .overlay(PreviewShape().strokeBorder(Desk.hairline, lineWidth: 0.5))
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
                Color.clear.preference(key: HeroSwitchFrameKey.self,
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
    /// Whether this row is the top or the bottom of the list: its share of the card's corner
    /// radius (22) follows it under the hand, while the joins between rows stay square, so
    /// the rows still read as one card at rest. A single row takes both, so all four corners
    /// and the hairline round them give way with it.
    var top = false
    var bottom = false
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    func makeBody(configuration: Configuration) -> some View {
        let shape = UnevenRoundedRectangle(topLeadingRadius: top ? 22 : 0,
                                           bottomLeadingRadius: bottom ? 22 : 0,
                                           bottomTrailingRadius: bottom ? 22 : 0,
                                           topTrailingRadius: top ? 22 : 0,
                                           style: .continuous)
        return configuration.label
            // The whole minimized Mac gives way under the hand: its card surface, the
            // pressed grey over it, and its picture, words and chevron. Each row brings
            // its own share of the card — the outer corners included — rather than a
            // shared surface that cannot give way for one row and leaves the original
            // standing behind the shrunken slab. The pressed grey sits over the card, so
            // both follow the shrunk cell's edge.
            .background {
                shape.fill(Desk.card)
                    .overlay { shape.fill(Desk.raised.opacity(configuration.isPressed ? 0.8 : 0)) }
            }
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
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    var body: some View {
        Text(ready ? "JIT on" : "JIT off")
            .font(.system(size: 13, weight: .semibold))
            .foregroundStyle(ready ? Desk.good : Desk.warn)
            .padding(.horizontal, 11)
            .padding(.vertical, 5)
            .background((ready ? Desk.good : Desk.warn).opacity(0.13), in: Capsule())
            .animation(reduceMotion ? nil : DeskMotion.press, value: ready)
    }
}

private struct FactTile: View {
    let title: String
    let value: String
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    var body: some View {
        VStack(alignment: .leading, spacing: 3) {
            Text(title).font(.system(size: 13)).foregroundStyle(Desk.dim)
            Text(value)
                .font(.system(.title3, design: .rounded, weight: .bold))
                .foregroundStyle(Desk.text).lineLimit(1)
                .contentTransition(.numericText())
                .animation(reduceMotion ? nil : DeskMotion.press, value: value)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(15)
        .deskCard()
    }
}

/// Where each hero picture and each row's picture sit in the window, kept without
/// invalidating anything: the preferences write land here on every scroll frame, and
/// only the swap reads the box when it is asked for (`switchTo`). State copies re-ran
/// the whole page for every frame of a scroll to keep themselves current; the swap
/// needs the frames at its own moment, not the page re-rendering for every scroll to
/// hold them. Main-thread only: written from the preference callbacks, read at the tap.
final class SwapFrameStore {
    var hero: [UUID: CGRect] = [:]
    var row: [UUID: CGRect] = [:]
}

/// The Home page's header: the title, the build's version beside it (tap for the commit;
/// tap the commit to copy it, with a copy icon beside it), and the JIT state under it.
/// Its own view, so its own scroll reading lives here: the title pins and the header
/// scales as the page overscrolls, and the page under it — the hero, the tiles, the
/// rows — has no reason to redraw for a scroll frame. The title, the version and the
/// badge scale as one piece anchored at the header's bottom, and blur out as the title
/// pins. What it reports the root (`DeskPageTitleKey`, folded at the pin's threshold)
/// is the pin state alone; the overscroll's growth never travels past this view.
private struct HomeHeader: View {
    let jitReady: Bool
    /// How far the page has scrolled from the header's rest place: negative while the
    /// page overscrolls down past its top, 0 at rest, positive under the tabs.
    @State private var headerScroll: CGFloat = 0
    @State private var headerRest: CGFloat?
    @State private var headerWidth: CGFloat = 0
    @State private var headerTitleSize: CGSize = .zero
    /// Whether the page has scrolled past the pin threshold. Eased from one state to the
    /// other — the title does not follow the scroll point by point.
    @State private var headerPinned = false
    /// The version swaps for the build's commit for two seconds.
    @State private var commitShown = false
    @State private var commitCopied = false
    @State private var commitHide: Task<Void, Never>?
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    /// Whether the page is at its rest scale and visible. The page scales out of rest for
    /// a session's sake — the settle's hold, the flights' 0.96 — and a reading taken
    /// mid-scale is a phantom scroll: it pins the title and grows the header while the
    /// page is flying, which is what made the title vanish a frame into a start.
    @Environment(\.deskPageResting) private var resting

    var body: some View {
        let collapsed: CGFloat = headerPinned ? 1 : 0
        let scroll = headerScroll
        let blockScale: CGFloat = scroll < 0
            ? Desk.titleScale(pinned: false, offset: scroll) : 1
        let pinScale: CGFloat = headerPinned ? Desk.titlePinnedScale : 1
        // Centred as it pins, and held `titleCollapse` points above its rest place on
        // screen while the page scrolls under it — the same pin the tab title had.
        let x = collapsed * ((headerWidth - headerTitleSize.width * pinScale) / 2 - 8)
        let y = headerPinned ? scroll - Desk.titleCollapse : 0
        return ZStack(alignment: .topLeading) {
            VStack(alignment: .leading, spacing: 8) {
                HStack(alignment: .firstTextBaseline, spacing: 10) {
                    // The title's layout place: its width keeps the version beside it.
                    Text("Henge")
                        .font(.system(.largeTitle, design: .rounded, weight: .bold))
                        .lineLimit(1)
                        .opacity(0)
                        .accessibilityHidden(true)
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
                        .animation(reduceMotion ? nil : DeskMotion.glide, value: commitShown)
                    }
                    .buttonStyle(.plain)
                    // As the title pins, the version and commit blur out with it, so neither
                    // stands beside the pinned title on its own. A tap only answers while it
                    // is still read.
                    .blur(radius: reduceMotion ? 0 : 10 * collapsed)
                    .opacity(1 - collapsed)
                    .allowsHitTesting(collapsed < 0.5)
                    .accessibilityLabel(commitShown ? "Copy the commit \(HengeBuild.commit)" : "Version \(HengeBuild.version)")
                }
                JITBadge(ready: jitReady)
                    .blur(radius: reduceMotion ? 0 : 10 * collapsed)
                    .opacity(1 - collapsed)
            }
            // The title itself, drawn here in the page: it leaves, scales and fades with
            // the page like any other view (a tab switch, a start's flight, the page under
            // a closing pushed view), and pins on its own scroll reading.
            Text("Henge")
                .font(.system(.largeTitle, design: .rounded, weight: .bold))
                .foregroundStyle(Desk.text)
                .lineLimit(1)
                .fixedSize()
                // Pinned, the title is the root's copy above the scroll edge: the handover
                // swaps the two copies' opacity in one frame (its own `transaction`), so
                // one title travels through the pin and the let-go both, and nothing
                // appears early or fades. Hidden from reading while the root's copy is
                // the title.
                .opacity(1 - collapsed)
                .transaction { $0.animation = nil }
                .accessibilityHidden(collapsed > 0.5)
                .background {
                    GeometryReader { proxy in
                        Color.clear.preference(key: HomeHeaderKey.self,
                                               value: HomeHeaderInfo(size: proxy.size))
                    }
                }
                .scaleEffect(pinScale, anchor: .topLeading)
                .offset(x: x, y: y)
        }
        // Pulled down past its top, the whole header scales as one piece, anchored at its
        // bottom: the title, the version and the JIT badge grow upward together.
        .scaleEffect(blockScale, anchor: .bottomLeading)
        .padding(.leading, 8)
        .frame(maxWidth: .infinity, alignment: .leading)
        // Above the content under the title: once pinned, the hero and the rows scroll
        // under it instead of over it (the same lift the shared title modifier carries).
        .zIndex(1)
        // Read scrolled and unscaled, outside the scale above: a reading inside the scaled
        // header followed the scale and fed it back.
        .background {
            GeometryReader { geo in
                let y = geo.frame(in: .named("page scroll")).minY
                Color.clear.preference(key: HomeHeaderKey.self,
                                       value: HomeHeaderInfo(y: y, width: geo.size.width))
                    .preference(key: DeskPageTitleKey.self,
                                value: ["macs": DeskPageTitleState(title: "Henge",
                                                                    offset: headerPinned ? Desk.titleCollapse * Desk.titlePinFraction : 0)])
            }
        }
        .onPreferenceChange(HomeHeaderKey.self) { info in
            // A reading is only true at rest: mid-scale it is a phantom scroll.
            guard resting else { return }
            if info.width > 0, info.width != headerWidth {
                headerWidth = info.width
                // The column changed width (rotation): the title starts over at rest.
                headerRest = nil
                headerScroll = 0
                if headerPinned {
                    withAnimation(reduceMotion ? nil : DeskMotion.pin) { headerPinned = false }
                }
            }
            if info.size.width > 0, info.size != headerTitleSize { headerTitleSize = info.size }
            guard let y = info.y else { return }
            if headerRest == nil { headerRest = y }
            guard let base = headerRest else { return }
            let scroll = base - y
            headerScroll = scroll
            let pin = scroll >= Desk.titleCollapse * Desk.titlePinFraction
            if pin != headerPinned {
                withAnimation(reduceMotion ? nil : DeskMotion.pin) { headerPinned = pin }
            }
        }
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
}

/// Where the hero picture sits in the window, for the swap flight: the outgoing picture
/// shrinks back from exactly this rectangle.
private struct HeroSwitchFrameKey: PreferenceKey {
    static var defaultValue: [UUID: CGRect] = [:]
    static func reduce(value: inout [UUID: CGRect], nextValue: () -> [UUID: CGRect]) {
        value.merge(nextValue()) { _, new in new }
    }
}

/// Where each list row's picture sits in the window, for the swap flight: the incoming
/// picture rises out of exactly this rectangle.
private struct RowSwitchFrameKey: PreferenceKey {
    static var defaultValue: [UUID: CGRect] = [:]
    static func reduce(value: inout [UUID: CGRect], nextValue: () -> [UUID: CGRect]) {
        value.merge(nextValue()) { _, new in new }
    }
}

/// One hero swap in flight: the incoming Mac's picture rising out of its row, the
/// outgoing one's sinking back into its row. Its rectangles are the hero picture's and
/// the row picture's: `heroFrom` and `rowFrom` the hero and the pressed row at the
/// tap, `heroTo` the hero slot the incoming Mac takes (its own height), `rowTo` the
/// row born for the outgoing Mac at the tap — measured after it (see `switchTo`).
private struct SwitchFlight {
    let from: VirtualMac
    let to: VirtualMac
    let heroFrom: CGRect
    /// The hero slot the flight lands in: the incoming Mac's own height (`switchTo`), so the
    /// picture lands on the hero it becomes rather than on the leaving Mac's shape. Held rather
    /// than constant: the slot is measured again on the settled layout before the flight runs,
    /// so a swap across two screen shapes still lands where the new hero is drawn.
    var heroTo: CGRect
    let rowFrom: CGRect
    /// The row the outgoing picture lands in: measured on the first layout after the
    /// tap (`onPreferenceChange(RowSwitchFrameKey.self)`), before the flight starts.
    var rowTo: CGRect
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

/// What the Home header reports to itself: where it sits in the page's scroll space (`y`),
/// the width of its column, and the title's own drawn size. Partial values merge, so the
/// header's reading and the title's size arrive together.
private struct HomeHeaderInfo: Equatable {
    var y: CGFloat?
    var width: CGFloat = 0
    var size: CGSize = .zero
}

private struct HomeHeaderKey: PreferenceKey {
    static var defaultValue: HomeHeaderInfo = HomeHeaderInfo()
    static func reduce(value: inout HomeHeaderInfo, nextValue: () -> HomeHeaderInfo) {
        let next = nextValue()
        if let y = next.y { value.y = y }
        if next.width > 0 { value.width = next.width }
        if next.size.width > 0 { value.size = next.size }
    }
}
