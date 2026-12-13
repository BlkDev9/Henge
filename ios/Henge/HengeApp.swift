import SwiftUI
import AVFAudio

@main
struct HengeApp: App {
    /// Answers for external display scenes before iOS 27 (LegacyExternalDisplay.swift).
    @UIApplicationDelegateAdaptor(HengeAppDelegate.self) private var appDelegate
    @Environment(\.scenePhase) private var scenePhase

    init() {
        // Order matters: HengeLog takes over stderr, so the engine's and the JIT
        // allocator's first lines land in Documents/henge.log too.
        HengeLog.start()
        HengeLog.log("boot", "address space: \(henge_largest_reservation_gb()) GB can be reserved in one piece")
        EngineTuning.apply()
        HardwareShortcutMapper.migrateSettings()
        HengeLog.logFootprint("app-launch")
        JITBootstrap.noteLaunchState()
        HengeLog.log("app", "increased memory limit: \(Entitlements.increasedMemory ? "yes" : "no"); extended addressing: \(Entitlements.extendedAddressing ? "yes" : "no"); limit \(Entitlements.memoryLimitAtLaunch >> 20) MB")
        // Without the guard, a brk no debugger answers kills the app instead of failing.
        JITBootstrap.installTrapGuard()
        try? AVAudioSession.sharedInstance().setCategory(.playback, options: [.mixWithOthers])
        Machines.shared.collectImports()
        // The screen's light drives the accent: measure the last-used Mac's preview here,
        // after the machines are known and before anything is drawn, so the first frame is
        // already in its hue.
        DeskGlow.measure(Machines.shared.all.max {
            ($0.lastUsed ?? $0.added) < ($1.lastUsed ?? $1.added)
        })
        // The display question: does this iOS have Apple's paravirtualized graphics at all?
        for path in ["/System/Library/Frameworks/ParavirtualizedGraphics.framework/ParavirtualizedGraphics",
                     "/System/Library/PrivateFrameworks/ParavirtualizedGraphics.framework/ParavirtualizedGraphics"] {
            HengeLog.log("app", "\(path): \(dlopen(path, RTLD_LAZY) != nil ? "present" : "absent")")
        }
    }

    var body: some Scene {
        WindowGroup {
            RootView()
                .onOpenURL { url in HengeLog.log("app", "opened with \(url.absoluteString)") } // henge:// back from LocalDevVPN
        }
    }
}

struct RootView: View {
    enum Tab: Hashable { case macs, install, settings }

    @ObservedObject private var machines = Machines.shared
    @ObservedObject private var jit = JITCoordinator.shared
    /// The Mac's screen light: what the accent follows, so the app recolours when it changes.
    @ObservedObject private var glow = DeskGlow.shared
    @Environment(\.scenePhase) private var scenePhase
    @State private var running: VirtualMac?
    /// The session blurred out and ready to leave: closing drives the blur-out with state,
    /// because a removal transition froze halfway whenever another update landed during it.
    @State private var sessionDown = false
    /// The start's opening: the Mac whose preview flies from the hero to cover the screen,
    /// how far it has grown and blurred into black, the picture itself, and the page
    /// blurred out behind it.
    @State private var bootZoom: VirtualMac?
    @State private var zoomOut = false
    @State private var pageHidden = false
    @State private var zoomImage: UIImage?
    /// Where each hero picture sits in the window, in global points: the start's flying
    /// copy leaves from exactly that rectangle, corner radius and all.
    @State private var previewFrames: [UUID: CGRect] = [:]
    @State private var tab = Tab.macs
    /// Bumped when the chosen tab's pill is pressed again: the page pops back to its top
    /// and scrolls up to its title.
    @State private var popToRoot: [Tab: Int] = [:]
    /// Which tab's stack sits on a pushed page: the scroll edge hides while the visible
    /// tab is pushed, so a pushed page's back button is never under it.
    @State private var pushed: [Tab: Bool] = [:]
    @AppStorage(DeskAppearance.key) private var appearance = DeskAppearance.system
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        ZStack {
            // On iPad the pill floats over the pages, so a page's content passes behind it as it
            // scrolls. The pages keep their titles clear of the pill themselves. iPhone keeps
            // the pill in a row at the bottom.
            VStack(spacing: 0) {
                if Device.isPad {
                    ZStack(alignment: .top) {
                        pages
                        // The scroll edge fades with the page while a start flies, but it
                        // never scales with it: a scaled gradient pulls its top edge off
                        // the window's top and shows the bare strip above it.
                        scrollEdge
                            .opacity(pageHidden ? 0 : 1)
                            .animation(reduceMotion ? nil : .easeInOut(duration: 0.4).delay(0.12), value: pageHidden)
                        tabBar
                    }
                } else {
                    pages
                    tabBar.padding(.bottom, 4)
                }
            }
            // The page colour fills the window outside the blur: with the background under
            // the filter, the blurred page stopped at the safe area and the strips above and
            // below it stayed black. The blur bleeds into them now.
            .blur(radius: jit.busy ? 40 : 0)
            // An ease, not the shared spring: a spring overshoots a blur's radius at the
            // end of the fade, and the page's gradients band as it settles back.
            .animation(reduceMotion ? nil : .easeInOut(duration: 0.35), value: jit.busy)
            .background(Desk.page.ignoresSafeArea())
            .overlay {
                // Connecting the JIT helper can hold the app still for seconds while the
                // debugger attaches: the page blurs hard under a dark wash, a wheel that
                // keeps turning, and the lines over it fade with the blur, in and out.
                if jit.busy {
                    StatusOverlay(title: jit.status ?? "Enabling JIT…",
                                  subtext: "The screen may hold still while the debugger attaches.")
                        .transition(.opacity)
                }
            }
            .allowsHitTesting(!jit.busy)
            bootZoomOverlay
            if let running {
                SessionView(mac: running) { closeSession() }
                    .environment(\.colorScheme, .dark) // still dark while it fades out over a light page
                    // With no preview to fly, the session blurs in over the page (the
                    // macSwap transition); a start with one hands over on the preview's
                    // black. Closing fades it back out and settles it a little smaller —
                    // state-driven, so a mid-flight update can only snap to the end, never
                    // freeze halfway — with no blur: a blur that hides the Mac's own picture
                    // turns every line of text on the session into blocks, the stopped card's
                    // and the boot veil's alike, and the fade carries the close on its own.
                    .transition(reduceMotion ? .opacity : .macSwap)
                    .opacity(sessionDown ? 0 : 1)
                    .scaleEffect(sessionDown ? 0.96 : 1)
            }
        }
        // No animation here on `running`: the session's opening and closing are driven by
        // state (startMac, closeSession), and an animation on the whole stack would also
        // crossfade the black the start's preview ends on.
        .background(WindowStyle(style: running != nil ? .dark : appearance.style))
        .onPreferenceChange(PreviewFrameKey.self) { frames in
            // Where the hero's pictures sit: the start's flying copy leaves from exactly
            // these rectangles. Frames are kept for Macs that are off screen.
            for (id, frame) in frames where frame.width > 0 { previewFrames[id] = frame }
        }
        .sheet(isPresented: $jit.showSetup) { JITSetupFlow() }
        .task(id: scenePhase) {
            guard scenePhase == .active else { return }
            machines.collectImports()
            jit.enableAtLaunchIfAsked()
            // StikDebug can launch Henge before it attaches. A task also runs
            // on the first appearance, when there may be no phase change.
            for _ in 0..<100 {
                guard !Task.isCancelled else { return }
                if JITBootstrap.prewarmed || JITBootstrap.isLive {
                    jit.objectWillChange.send()
                    return
                }
                if JITBootstrap.debuggedFlag || JITBootstrap.canGrantOwnJIT {
                    JITBootstrap.prewarm()
                    // Readiness lives outside the observable coordinator.
                    jit.objectWillChange.send()
                    return
                }
                do { try await Task.sleep(nanoseconds: 100_000_000) }
                catch { return } // going into the background cancels this wait
            }
        }
        .onChange(of: jit.attachGeneration) { _ in JITBootstrap.prewarm() } // the built-in helper attached
        .onChange(of: scenePhase) { phase in
            // To the background: iOS may kill Henge from there without ever reaching the engine's own
            // stop path, and the translation this boot did is what the next start would replay.
            // Returns at once when the cache is off (no HV_TRANS_CACHE).
            if phase == .background { henge_vm_trans_cache_save() }
        }
        .task { // testing only: HENGE_AUTOPILOT
            await Autopilot.run { mac in
                // A session still on screen (its Mac stopped) is closed first: the same value again would start nothing.
                guard running != nil else { running = mac; return }
                closeSession()
                DispatchQueue.main.asyncAfter(deadline: .now() + 1) { running = mac }
            }
        }
    }

    /// The three pages, in one place whether the pill floats over them or sits below them.
    /// Each stack reports whether it is pushed: the scroll edge yields to pushed pages, so
    /// their navigation bar (the back button) is never drawn under it.
    private var pages: some View {
        ZStack {
            page(HomeView(start: startMac, zoomingID: bootZoom?.id ?? running?.id,
                          tab: $tab, popToken: popToRoot[.macs] ?? 0,
                          pushed: pushedBinding(.macs)), .macs)
            page(InstallView(active: tab == .install, popToken: popToRoot[.install] ?? 0), .install)
            page(SettingsView(active: tab == .settings, popToken: popToRoot[.settings] ?? 0,
                              pushed: pushedBinding(.settings)), .settings)
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        // While a start's preview flies to the screen the page behind it fades out and
        // settles a little smaller, the way an app opening takes its launcher with it. The
        // blur is what is gone: it moved the picture the copy has just left. The page comes
        // back as the session closes over it.
        .opacity(pageHidden ? 0 : 1)
        .scaleEffect(pageHidden ? 0.96 : 1)
    }

    /// Whether the tab's stack sits on a pushed page, as a binding the page keeps current.
    private func pushedBinding(_ t: Tab) -> Binding<Bool> {
        Binding(get: { pushed[t] ?? false }, set: { pushed[t] = $0 })
    }

    /// Closes the session: the blur-out runs first, and the view leaves once it is gone.
    /// Left to a removal transition, the close froze halfway whenever another update landed
    /// during it (the glow a closing Mac records, for one) — state and a timer end at the end.
    /// The page fades back in behind the fading session, from the start's fade-out.
    private func closeSession() {
        guard running != nil, !sessionDown else { return }
        guard !reduceMotion else { running = nil; return }
        withAnimation(DeskMotion.swap) { sessionDown = true }
        Task { @MainActor in
            try? await Task.sleep(nanoseconds: 560_000_000)
            guard sessionDown else { return }
            running = nil
            sessionDown = false
            withAnimation(DeskMotion.swap) { pageHidden = false }
        }
    }

    /// The start's opening: the hero's preview flies from its place in the card to cover the
    /// screen — the same picture, growing out of the geometry it had — while the page behind
    /// it fades out and settles a little smaller. Near the end the copy blurs into black, and
    /// the session takes over, black with "Mac is starting". Nothing covers the page but the
    /// flying preview and the black it carries with it. Home has already brought the page to
    /// its top (HomeView's beginStart), so the picture leaves from where it is drawn. Without
    /// a preview to fly, or with Reduce Motion, the session opens with its own blur-in.
    private func startMac(_ mac: VirtualMac) {
        guard running == nil, bootZoom == nil else { return }
        zoomImage = UIImage(contentsOfFile: MacPreview.file(for: mac).path)
        guard !reduceMotion, zoomImage != nil, previewFrames[mac.id] != nil else {
            // No preview to fly (or Reduce Motion): the session opens with its own blur-in.
            // The page and the pill are hidden first so `pageHidden` means one thing —
            // a session is up — and the pill fades back in with the page when it closes
            // (`closeSession`), instead of staying lit under the blur-in and popping
            // through the close ahead of the page.
            withAnimation(reduceMotion ? nil : DeskMotion.swap) {
                running = mac
                if !reduceMotion { pageHidden = true }
            }
            return
        }
        // The copy takes the hero's place in the same frame it is asked for; the page fades
        // under it over the flight's own run, so the two are one movement.
        bootZoom = mac
        withAnimation(.easeInOut(duration: 0.4).delay(0.12)) { pageHidden = true }
        Task { @MainActor in
            try? await Task.sleep(nanoseconds: 120_000_000)
            guard bootZoom?.id == mac.id else { return }
            zoomOut = true
            try? await Task.sleep(nanoseconds: 520_000_000)
            guard bootZoom?.id == mac.id else { return }
            // The black the picture blurred into is on screen: the session opens under it,
            // and the copy leaves only once the session has drawn its own black, so no
            // crossfade can show the page between the two.
            running = mac
            try? await Task.sleep(nanoseconds: 80_000_000)
            guard bootZoom?.id == mac.id else { return }
            bootZoom = nil
            zoomOut = false
        }
    }

    /// The start's flying preview: it leaves from the hero picture's own rectangle in the
    /// window — the same picture at the same size and corner radius — and grows, without
    /// ever changing its aspect, until it covers the screen. Its blur and the black over it
    /// rise as it lands, so the session opens on black.
    @ViewBuilder private var bootZoomOverlay: some View {
        if let bootZoom, let zoomImage, let source = previewFrames[bootZoom.id] {
            GeometryReader { geo in
                let origin = geo.frame(in: .global).origin
                // The hero picture's rectangle in this overlay's own space, wherever the
                // window's safe areas put the overlay's edges.
                let start = source.offsetBy(dx: -origin.x, dy: -origin.y)
                let screen = CGRect(origin: .zero, size: geo.size)
                // However far the picture must grow for both the screen's width and its
                // height to be covered.
                let grow = max(screen.width / start.width, screen.height / start.height)
                ZStack {
                    Image(uiImage: zoomImage)
                        .resizable()
                        .scaledToFill()
                        .frame(width: start.width, height: start.height)
                        // The blur comes first, inside the clip: an opaque blur under it
                        // squared the hero's rounded corners off the moment the flight
                        // began, and the copy read as a plain rectangle leaving the card.
                        .blur(radius: zoomOut ? 20 : 0)
                        .clipShape(RoundedRectangle(cornerRadius: 18, style: .continuous))
                        .scaleEffect(zoomOut ? grow : 1)
                        .position(x: zoomOut ? screen.midX : start.midX,
                                  y: zoomOut ? screen.midY : start.midY)
                        // One motion, from the picture's place to the screen. The picture's
                        // frame is fixed at its own size, so nothing re-lays itself out
                        // inside the zoom.
                        .animation(.easeInOut(duration: 0.4), value: zoomOut)
                    Color.black
                        .opacity(zoomOut ? 1 : 0)
                        .animation(.easeIn(duration: 0.22).delay(0.12), value: zoomOut)
                }
            }
            .ignoresSafeArea()
            .allowsHitTesting(false)
            .accessibilityHidden(true)
            // It takes the hero's place in the same frame, at the same picture: no fade,
            // which would let the page show through the zoom.
            .transition(.identity)
        }
    }

    /// One tab's page, kept alive so its state survives a switch. It fades in with the same
    /// spring the Home page arrives with, and comes up from 98% while it does. The scale is
    /// anchored at the bottom: anchored at the top, it pulled the page's bottom edge up for
    /// the whole spring, and the bottom of the interface was missing until it ended.
    private func page(_ content: some View, _ t: Tab) -> some View {
        content
            // The page fills its slot before the fade, so the layer always has the whole
            // page's bounds.
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .opacity(tab == t ? 1 : 0)
            .scaleEffect(tab == t ? 1 : 0.98, anchor: .bottom)
            .allowsHitTesting(tab == t)
            .accessibilityHidden(tab != t)
            .animation(reduceMotion ? nil : DeskMotion.appear, value: tab == t)
            .tint(Desk.accentLight)
    }

    /// Whether the scroll edge is covered up: while the visible tab's stack sits on a
    /// pushed page (machine settings, Keyboard, Engine settings), the edge would draw over
    /// that page's navigation bar — the back button with it — so it stands down.
    private var edgeCovered: Bool { pushed[tab] ?? false }

    /// The scroll edge under the pill: the page's own colour runs from 80% at the very top
    /// to nothing at the edge's bottom, so content sliding under the pill dissolves into
    /// the page. The gradient alone shades it; there is no blur. iPad only: the iPhone's
    /// pill sits below the pages, over nothing.
    private var scrollEdge: some View {
        LinearGradient(stops: [
            .init(color: Desk.page.opacity(0.8), location: 0),
            .init(color: Desk.page.opacity(0), location: 1),
        ], startPoint: .top, endPoint: .bottom)
        .frame(height: 96)
        .frame(maxWidth: .infinity, alignment: .leading)
        .ignoresSafeArea(edges: .top)
        .opacity(edgeCovered ? 0 : 1)
        .animation(reduceMotion ? nil : DeskMotion.panel, value: edgeCovered)
        .allowsHitTesting(false)
    }

    /// The tabs: a pill of the three, on the session's thin material. It is its own view, so
    /// a finger dragged across it redraws the bar alone, not the pages behind it.
    ///
    /// It fades with the page while a start flies and while the session closes over it:
    /// driven by `pageHidden` alone, so the same animations that take the page out (the
    /// flight's ease in `startMac`, the swap on close in `closeSession`) take the pill out
    /// and bring it back exactly with the page — never lit over the flying preview, and
    /// never popping through the session's closing fade ahead of the page it belongs to.
    /// Hidden, it also stops answering touches and accessibility, as the page does.
    private var tabBar: some View {
        TabPill(tab: $tab, reselect: { popToRoot[$0, default: 0] += 1 })
            .padding(.horizontal, 16)
            .opacity(pageHidden ? 0 : 1)
            .allowsHitTesting(!pageHidden)
            .accessibilityHidden(pageHidden)
    }
}

/// The tab bar: three pills on the session's thin material, and one highlight under the
/// chosen tab. A drag across the bar scrolls the selection with the finger — the highlight
/// rides between the two pills it is over, and the tab under it becomes the tab — and the
/// whole bar comes up a little while the finger is on it. Its own view: the finger's
/// position is its state, and the pages behind the bar have no reason to redraw for it.
private struct TabPill: View {
    @Binding var tab: RootView.Tab
    /// Pressing the pill of the tab already on: its page pops to the top and scrolls up.
    let reselect: (RootView.Tab) -> Void
    /// Where each pill sits, in the bar's own space, and how far across it a finger is.
    @State private var frames: [RootView.Tab: CGRect] = [:]
    /// How far the finger has travelled since it landed, in the bar's own space: the
    /// highlight rides this from where it stood when the finger came down, so landing on
    /// a pill away from the chosen one does not teleport the slab onto the finger — it
    /// stays where it was until the hand actually moves, like iOS's segmented controls.
    @State private var dragTranslation: CGFloat?
    /// A finger is on the bar, before it has moved far enough to be a drag: the bar
    /// comes up as soon as it is touched, not only once the drag is recognised.
    @State private var touching = false
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    /// Whether the hand is driving the highlight right now.
    private var dragging: Bool { dragTranslation != nil }

    /// The three tabs in the pill's order: the highlight is placed between them in this order.
    private var tabs: [RootView.Tab] { [.macs, .install, .settings] }

    /// The finger's x as a fractional slot: 0 at the first pill's centre, 2 at the last's,
    /// so the highlight can sit between two of them while the finger is there.
    private func slotFraction(at x: CGFloat) -> CGFloat? {
        let centres = tabs.compactMap { frames[$0]?.midX }
        guard centres.count == tabs.count, let first = centres.first, let last = centres.last,
              last > first else { return nil }
        if x <= first { return 0 }
        if x >= last { return CGFloat(centres.count - 1) }
        for i in 0..<(centres.count - 1) where x < centres[i + 1] {
            return CGFloat(i) + (x - centres[i]) / (centres[i + 1] - centres[i])
        }
        return CGFloat(centres.count - 1)
    }

    /// Which tab sits under the finger.
    private func slot(at x: CGFloat) -> RootView.Tab? {
        guard let fraction = slotFraction(at: x) else { return nil }
        return tabs[min(max(Int(fraction.rounded()), 0), tabs.count - 1)]
    }

    /// The highlight's rectangle: the pill under the finger, blended into its neighbour by
    /// how far between the two the finger is, so it rides the hand instead of jumping from
    /// slot to slot. While the finger travels it is driven by the finger's translation from
    /// where it landed — its own centre plus how far the hand has moved — so it stays put
    /// until the hand moves and then follows the hand, never the landing point. At rest it
    /// is the chosen tab's pill.
    private var highlightRect: CGRect? {
        let placed = tabs.compactMap { frames[$0] }
        guard placed.count == tabs.count,
              let anchor = frames[tab],
              let fraction = slotFraction(at: dragTranslation.map { anchor.midX + $0 } ?? anchor.midX) else { return nil }
        let i = min(Int(fraction), placed.count - 2)
        let t = fraction - CGFloat(i)
        let a = placed[i], b = placed[i + 1]
        return CGRect(x: a.minX + (b.minX - a.minX) * t,
                      y: a.minY + (b.minY - a.minY) * t,
                      width: a.width + (b.width - a.width) * t,
                      height: a.height + (b.height - a.height) * t)
    }

    var body: some View {
        HStack(spacing: 4) {
            ForEach(tabs, id: \.self) { t in
                Button {
                    // Pressing the tab already on: its page pops back to the top and scrolls
                    // up. A new tab: over to it, with the settle the pages arrive with.
                    if tab == t {
                        reselect(t)
                    } else {
                        withAnimation(reduceMotion ? nil : DeskMotion.appear) { tab = t }
                    }
                } label: {
                    // One weight for every label: a weight that stepped to semibold on the chosen
                    // tab widened it, and the hidden copy that held the width back made each
                    // pill's inner padding a different size. Colour alone says which is chosen.
                    HStack(spacing: 6) {
                        Image(systemName: t.symbol)
                        Text(t.title)
                            .font(.system(size: 14, weight: .semibold))
                    }
                    // The symbols do not all have the same height at this size, so the Macs pill
                    // was shorter than the other two and the bar's padding round it looked
                    // bigger. One height for every label makes every capsule the same size.
                    .frame(height: 20)
                    .foregroundStyle(tab == t ? Desk.accentLight : Desk.dim)
                    .padding(.horizontal, 15)
                    .padding(.vertical, 6)
                    // Where this pill sits, for the one highlight that is drawn for all
                    // three: pills are as wide as their labels, so their places are measured
                    // rather than worked out from the row's width.
                    .background {
                        GeometryReader { geo in
                            Color.clear.preference(key: TabPillFramesKey.self,
                                                   value: [t: geo.frame(in: .named("tab pill"))])
                        }
                    }
                }
                .buttonStyle(.plain)
                .accessibilityAddTraits(tab == t ? .isSelected : [])
            }
        }
        // One highlight for all three, behind the labels, sliding to the tab that was
        // chosen and riding the finger between two while the bar is dragged. Never
        // animated while a finger is on the bar: it is the finger's own position there,
        // and an implicit animation on the tab would leave it trailing behind the hand.
        // It is drawn for a frame it has not landed on yet too: `tab` changes mid-drag
        // before the highlight's own state catches up, and it must not wait for that.
        .background(alignment: .topLeading) {
            ZStack(alignment: .topLeading) {
                if let slab = highlightRect {
                    Capsule()
                        .fill(Desk.accentLight.opacity(0.14))
                        .frame(width: slab.width, height: slab.height)
                        .offset(x: slab.minX, y: slab.minY)
                }
            }
            .transaction { $0.animation = nil }
            .allowsHitTesting(false)
        }
        .animation(reduceMotion || dragging ? nil : DeskMotion.press, value: tab)
        .coordinateSpace(name: "tab pill")
        // A drag across the pill carries the selection with the finger: the slot under it
        // becomes the tab, live, and the highlight follows. Both are plain assignments, so
        // the bar answers the hand at once; the pages still arrive with their own spring.
        //
        // The bar itself is doing the picking up, below — the gesture sits on the padded
        // bar, not on the row: a gesture on the row alone ended at the row's edge and the
        // finger outran it, and a gesture on the buttons inside it lost against their own
        // presses, so the highlight only ever settled once the touch let go.
        .simultaneousGesture(
            DragGesture(minimumDistance: 0, coordinateSpace: .named("tab pill"))
                .onChanged { value in
                    touching = true
                    dragTranslation = value.translation.width
                    if let centre = frames[tab]?.midX {
                        if let chosen = slot(at: centre + value.translation.width) { tab = chosen }
                    }
                }
                .onEnded { value in
                    // Where the finger left the bar is the tab it chose, even if it stopped
                    // in the gap between two pills. Lifting it settles the highlight into
                    // that pill and brings the bar back down.
                    if let centre = frames[tab]?.midX {
                        if let chosen = slot(at: centre + value.translation.width) { tab = chosen }
                    }
                    dragTranslation = nil
                    touching = false
                }
        )
        .simultaneousGesture(
            SpatialTapGesture()
                .onEnded { value in
                    // A tap on the pill is the button's own business; this only sees the
                    // touch end, so a held bar comes back down however it was let go.
                    touching = false
                    dragTranslation = nil
                }
        )
        // A hand on it: the bar comes up a little, the way a control under a finger does.
        // From `touching`, set by the drag above the moment the finger lands — before
        // any travel, and from a hold too: waiting for the drag's own recognition is
        // why a held bar never rose. The scale sits outside everything the bar draws —
        // the capsule and both paddings are inside it — so the background grows with
        // the buttons under the finger instead of the labels alone.
        .padding(.vertical, 4)
        .padding(.horizontal, 4)
        // The thin material the session's floating controls take, so the bar reads as the same
        // surface as the rest of Henge: the page behind it blurs as it scrolls past. A grey
        // shade goes over it in light mode, or the pill vanished into the white page. Hit
        // testing is on, here on the whole bar: the touches this bar answers are the ones that
        // land on it, and a bar the gestures cannot see is a bar that never answers.
        .background {
            Capsule().fill(.thinMaterial)
            Capsule().fill(Desk.pillShade)
        }
        .contentShape(Capsule())
        .scaleEffect(touching ? 1.1 : 1)
        .animation(reduceMotion ? nil : DeskMotion.press, value: touching)
        // The pills' own places, for the one highlight that is drawn for all three.
        .onPreferenceChange(TabPillFramesKey.self) { places in
            if !places.isEmpty { frames = places }
        }
    }
}

/// Where a Mac's hero picture sits in the window, for the start's flying copy.
struct PreviewFrameKey: PreferenceKey {
    static var defaultValue: [UUID: CGRect] = [:]
    static func reduce(value: inout [UUID: CGRect], nextValue: () -> [UUID: CGRect]) {
        value.merge(nextValue()) { _, new in new }
    }
}

/// Where each pill of the tab bar sits, in the bar's own space: the one highlight is placed
/// from these, so it can ride the finger between two pills.
private struct TabPillFramesKey: PreferenceKey {
    static var defaultValue: [RootView.Tab: CGRect] = [:]
    static func reduce(value: inout [RootView.Tab: CGRect], nextValue: () -> [RootView.Tab: CGRect]) {
        value.merge(nextValue()) { _, new in new }
    }
}

extension RootView.Tab {
    var title: String {
        switch self { case .macs: "Macs"; case .install: "Install"; case .settings: "Settings" }
    }
    var symbol: String {
        switch self { case .macs: "macwindow"; case .install: "arrow.down.circle"; case .settings: "gearshape" }
    }
}

extension View {
    /// Husk's screens are written against an iOS 15 shim; Henge needs iOS 17, so this is the real thing.
    func hengeDestination<D: Hashable, C: View>(for data: D.Type, @ViewBuilder destination: @escaping (D) -> C) -> some View {
        navigationDestination(for: data, destination: destination)
    }
}
