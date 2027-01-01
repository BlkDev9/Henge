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
    /// The session faded out and ready to leave: closing drives the fade-out with state,
    /// because a removal transition froze halfway whenever another update landed during it.
    @State private var sessionDown = false
    /// The start's opening: how far the flying preview has grown and faded into black,
    /// and the page faded out behind it. The Mac the preview carries, its picture and its
    /// bounce live in `BootFlight.shared` instead of here: what fills them is the Start
    /// button's press-down, and a change in the root's state while the finger is still
    /// down is what swallowed a quick tap's action — the model's changes re-render only
    /// the overlay that draws them.
    @State private var zoomOut = false
    @State private var pageHidden = false
    /// The page settles a little smaller as a start's preview flies out over it, and is
    /// released in the same frame as a close begins — no animation: snapping back to full
    /// size while the page is still hidden cannot be seen, and the page then fades back
    /// at full size. Held on the close too, the scale animated the page's own scroll up
    /// under the shrinking picture — a jiggle in the middle of the animation.
    @State private var pageScaled = false
    /// A start the button's own action has asked for, still in its give (a quick tap's
    /// path: the bounce plays after the lift and the zoom waits 0.2 s for it). The press's
    /// recovery reads it: a press that came back must never clear the flight such a start
    /// is waiting on — the recovery's clear raced the delayed zoom and the start was
    /// lost. Set by the action's own path, cleared when the flight ends.
    @State private var startPending = false
    /// Where each hero picture sits in the window, in global points: the start's flying
    /// copy leaves from exactly that rectangle, corner radius and all. Kept in a box, not
    /// state: the preference lands here on every scroll frame, and only the flights read
    /// it (startPressed, startMac, closeSession) when they are asked for — a state copy
    /// re-ran the whole root for every frame of a scroll to keep itself current.
    @State private var previewStore = PreviewFrameStore()
    @State private var tab = Tab.macs
    /// The page the screen shows, and whether it is leaving: a switch fades the page
    /// leaving to nothing first, and `pageOn` takes the chosen one exactly then — the
    /// two pages never overlap for the half second a crossfade took, the new page never
    /// drawn over the one still fading out.
    @State private var pageOn = Tab.macs
    @State private var pageLeaving = false
    @State private var pageSwitch: Task<Void, Never>?
    /// Whether the page on screen has landed: false while the tab switch's fade and
    /// arrival spring are still running, so a page's numeric readings (the Settings
    /// rows, as the Details page's own) only roll once the page has settled.
    /// A close's pages arriving: while the session is up, the on page's settle is held at
    /// its start (the tab switch's 0.9), and the close's reveal releases it — the same
    /// settle a tab switch arrives with, on the zoom's own length, so the page settles as
    /// the preview shrinks home into the hero and is in place when the picture lands. Set
    /// unseen (the page is hidden behind the session) when a close begins; released at the
    /// reveal.
    @State private var arriveHeld = false
    /// Picks the settle's curve while a close's flight is under way: the tab switch's
    /// arrive spring everywhere else, the close's own (`DeskMotion.closeArrive`) here, so
    /// the settle completes with the preview's landing. Cleared when the flight clears.
    @State private var closeArriving = false
    @State private var pageSettled = true
    @State private var pageSettle: Task<Void, Never>?
    /// Bumped when the chosen tab's pill is pressed again: the page pops back to its top
    /// and scrolls up to its title.
    @State private var popToRoot: [Tab: Int] = [:]
    /// Which tab's stack sits on a pushed page: the scroll edge hides while the visible
    /// tab is pushed, so a pushed page's back button is never under it.
    @State private var pushed: [Tab: Bool] = [:]
    /// The accent blend the Home page publishes while a swap flies: the tab pill's
    /// colours, so the pill fade-switches with the Start button during the flight
    /// instead of waiting for the landing — when the recorded glow flips — and
    /// switching instantly. Nil at rest.
    @State private var accentBlend: DeskAccentBlend?
    /// What each tab page's title reported: its words, and how far the page has scrolled from
    /// its top. The root draws that title itself, shrinking and pinning it under the tabs.
    @State private var pageInfo: [String: DeskPageTitleState] = [:]
    /// The width of the page's title as drawn (large, unscaled): its centre is where the title
    /// settles once pinned, so the title can be centred without guessing its width.
    @State private var titleSize: CGSize = .zero
    /// The height of each page's header around its title (the title alone on Install and
    /// Settings, the title with its version and JIT badge on Home): the title grows upward
    /// from that header's bottom while the page overscrolls, so the root lifts the title it
    /// draws to the same anchor the page scales its header with.
    @State private var titleBlock: [String: CGFloat] = [:]
    /// The title's own opacity: 1 standing, 0 fully gone. A tab switch fades the old title out
    /// completely before the new page's title appears, never both at once.
    @State private var titleOpacity: Double = 1
    /// The words the root draws for the page's title. Changed outside the arrival's animation,
    /// while the title is at opacity 0, so the swap is never a crossfade of the old and new
    /// strings: inside `withAnimation`, SwiftUI drew both titles over each other for a frame.
    @State private var shownTitle = "Henge"
    /// Whether the page has scrolled past the pin threshold: false at rest, true once past
    /// `Desk.titlePinFraction` of its collapse travel. Eased from one state to the other — the
    /// title does not follow the scroll point by point.
    @State private var titlePinned = false
    /// The window's own top safe inset, measured outside the stacks (from the scene): the
    /// pushed pages' navigation bars change the stacks' insets, and this one is constant,
    /// so HomeView pins its top against it and nothing shifts under a push.
    @State private var windowTopInset: CGFloat = 0
    @AppStorage(DeskAppearance.key) private var appearance = DeskAppearance.system
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @Environment(\.colorScheme) private var colorScheme

    var body: some View {
        ZStack {
            // The pill floats over the pages on both, so a page's content passes behind it as
            // it scrolls and the thin material shows the views through: at the top on iPad,
            // at the bottom on iPhone. The pages keep their titles clear of the pill
            // themselves on iPad; on iPhone the pill is a safe-area inset, which keeps the
            // scroll's end clear of it.
            VStack(spacing: 0) {
                if Device.isPad {
                    // The scroll edge and the pill are root chrome, at the root's level:
                    // siblings of the pages, never inside them, so no page scale (the
                    // per-page settle, the stack's start-flight shrink) and no page
                    // transaction can move, freeze or shrink them. The edge itself
                    // fades only with the page's own fade (`pageHidden`) and stands
                    // down over a pushed page (`edgeCovered`); the pill likewise.
                    ZStack(alignment: .top) {
                        pages
                        scrollEdge
                            .zIndex(2)
                        // The preview flies above the page and its idle title, and under the
                        // scroll-edge gradient and a pinned mini title, which leaves upward
                        // with the tab pill instead (the `zIndex`es below).
                        bootZoomOverlay
                            .zIndex(1)
                        // The pinned title draws above the scroll edge, and is always
                        // present: at rest it sits unseen on the page title's own place,
                        // and at the pin it takes the travelling title's path over from
                        // it — the handover swaps the two copies' opacity in one frame
                        // (the `transaction` in `pageTitle`), so one title travels and
                        // nothing appears early or fades.
                        pageTitle
                            .zIndex(3)
                        tabBar
                            // Two points down: the bar's top line sits level with the
                            // page's own back button and the window's controls beside it
                            // (Stage Manager's, the Mac's), which it drew a hair above —
                            // the pill is centred on its labels and the row's padding is
                            // even all round, so the bar meets them on one line.
                            .padding(.top, 2)
                            .zIndex(3)
                    }
                } else {
                    // The page's own colour fades up over the last of the page, behind the
                    // pill: the iPad's scroll edge, at the other end of the window.
                    //
                    // The pill is root chrome, beside the pages in this stack as the iPad's
                    // is at the top: over the pages, so content scrolls beneath it and the
                    // thin material lets the views show through — as on iPad. The pill's
                    // old safe-area inset kept the scroll's end above it without a cut
                    // line, and its clearance stays as an inset on the pages themselves.
                    // Root chrome is also what the wash needs: hung inside the inset, it
                    // was clipped to the pill's own band and never read behind the pill's
                    // material; beside the pages it runs from the window's bottom edge,
                    // under the pill, over the pages.
                    //
                    // The top edge is the iPad's scroll edge at this end: it stays hidden
                    // at the top of a page (the page's own colour is all there is) and
                    // fades in as the title collapses, growing taller behind it, so the
                    // pinned title is readable over content scrolling under it.
                    ZStack(alignment: .top) {
                        pages
                            // The pill's clearance, as its old inset gave it: the pill's
                            // own 64 points and the four that were under it.
                            .safeAreaInset(edge: .bottom, spacing: 0) {
                                Color.clear.frame(height: 68)
                            }
                        // As on iPad: the preview flies above the page and its idle title,
                        // and under the top gradient and a pinned mini title.
                        bootZoomOverlay
                            .zIndex(1)
                        topEdge
                            .zIndex(2)
                        // The wash: over the pages, under the pill.
                        bottomEdge
                            .frame(maxHeight: .infinity, alignment: .bottom)
                            .zIndex(2)
                        // The pinned title draws above the top edge, as on iPad — always
                        // present, handed over in one frame at the pin.
                        pageTitle
                            .zIndex(3)
                        // The pill, over the wash: bottom-anchored at the window's bottom
                        // edge (the stack is full-bleed, as the pages' own colour is), its
                        // bottom fourteen points up — above the home indicator, whose line
                        // draws over its glass as it does over the native bar's.
                        tabBar
                            .frame(maxHeight: .infinity, alignment: .bottom)
                            .padding(.bottom, 14)
                            .zIndex(3)
                    }
                }
            }
            // The page colour fills the window outside the blur: with the background under
            // the filter, the blurred page stopped at the safe area and the strips above and
            // below it stayed black. The blur bleeds into them now.
            .blur(radius: jitScreenUp ? 40 : 0)
            // An ease, not the shared spring: a spring overshoots a blur's radius at the
            // end of the fade, and the page's gradients band as it settles back.
            .animation(reduceMotion ? nil : DeskMotion.enter, value: jitScreenUp)
            // Lighter only while the zoom flies: the page behind the preview reads more
            // against the black bezel, and the page's own shade is back after.
            .background((zoomOut ? Desk.zoomPage : Desk.page).ignoresSafeArea())
            .allowsHitTesting(!jitScreenUp)
            // The JIT status at the root's level, beside the blurred page — never
            // *inside* it: an overlay inside a blurred subtree is rasterized with
            // that subtree, and rotating mid-load (the debugger hold can run for
            // seconds) rebuilt the blurred layer in the old geometry, stranding the
            // wash and wheel half-covering the new window. At the root it
            // re-measures with the rotation like everything else. Its content scales
            // up and down as it comes and goes, and a status that changes swaps by
            // the titles' blur (see `JITStatusOverlay`).
            JITStatusOverlay(busy: jitScreenUp,
                             title: jit.status ?? "Starting Henge's JIT helper",
                             // Before the coordinator has named a step, the first step's
                             // own lines stand in (see the setup flow's overlay).
                             subtext: jit.detail ?? (jit.status == nil
                                 ? "Mounting DDI, this will take a few seconds" : nil),
                             done: jit.done)
            if let running {
                SessionView(mac: running) { closeSession() }
                    .environment(\.colorScheme, .dark) // still dark while it fades out over a light page
                    // With no preview to fly, the session fades in over the page (the
                    // macSwap transition); a start with one hands over on the preview's
                    // black. Closing fades it back out and settles it a little smaller —
                    // state-driven, so a mid-flight update can only snap to the end, never
                    // freeze halfway — with no blur: a blur that hides the Mac's own picture
                    // turns every line of text on the session into blocks, the stopped card's
                    // and the boot veil's alike, and the fade carries the close on its own.
                    // The scale is anchored at the bottom, on the same line the page below
                    // settles on (`pages`): at the default centre anchor both layers moved
                    // their bottom edges up for the whole spring, so the bottom of the
                    // interface appeared late — the old tab-switch defect, on the close.
                    .transition(reduceMotion ? .opacity : .macSwap)
                    .opacity(sessionDown ? 0 : 1)
                    .scaleEffect(sessionDown ? 0.96 : 1, anchor: .bottom)
            }
        }
        // No animation here on `running`: the session's opening and closing are driven by
        // state (startMac, closeSession), and an animation on the whole stack would also
        // crossfade the black the start's preview ends on.
        // Dark only while a Mac's session is up and no zoom covers the page: the window's
        // style turns dynamic colours dark with it, and the page behind a closing session
        // would turn dark in light mode until the session cleared. While the zoom runs
        // (`BootFlight.shared.mac`), the page behind stays the appearance's own, and the session inside
        // keeps its dark environment either way.
        .background(WindowStyle(style: running != nil && BootFlight.shared.mac == nil ? .dark : appearance.style))
        // The pages lighten behind the zoom as the root's own background does.
        .environment(\.deskZooming, zoomOut)
        .onPreferenceChange(DeskAccentBlendKey.self) { blend in
            accentBlend = blend
        }
        .onPreferenceChange(DeskPageTitleKey.self) { info in
            pageInfo = info
            // A title that changes while its page is on (Install's "Installing") swaps the
            // same way: outside any animation, in one piece.
            if let title = info[pageKey]?.title, title != shownTitle { shownTitle = title }
            let offset = info[pageKey]?.offset ?? 0
            let pin = offset >= Desk.titleCollapse * Desk.titlePinFraction
            if pin != titlePinned {
                withAnimation(reduceMotion ? nil : DeskMotion.pin) { titlePinned = pin }
            }
        }
        .onPreferenceChange(DeskTitleBlockKey.self) { block in
            titleBlock = block
        }
        .onPreferenceChange(PreviewFrameKey.self) { frames in
            // Where the hero pictures sit: the start's flying copy leaves from exactly
            // these rectangles. Frames are kept for Macs that are off screen.
            for (id, frame) in frames where frame.width > 0 { previewStore.note(id, frame) }
        }
        // The pill's choice switches the page, but not at once: the page leaving fades
        // to nothing first, and the chosen one arrives the moment it has (`switchPage`).
        .onChange(of: tab) { _, new in switchPage(to: new) }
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
                    jit.noteReady()
                    return
                }
                if JITBootstrap.debuggedFlag || JITBootstrap.canGrantOwnJIT {
                    JITBootstrap.prewarm()
                    // Readiness lives outside the observable coordinator; it publishes here.
                    jit.noteReady()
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
        // The window's smallest size: below this the bar's pills ran into the page's own
        // buttons — the back button, the window's controls beside it — so a window on an
        // iPad (Stage Manager's, or a Mac's) keeps at least this much room. A phone's window
        // is the device's own and has no size to set.
        // The window's constant top safe inset, for HomeView (see windowTopInset): read
        // from the root's own layout, which keeps it current — the one-shot scene read it
        // replaced could land before the safe area had settled, or on the wrong window
        // (the external display's own), and a zero there is the status bar's height the
        // page's top spacing loses.
        .background {
            GeometryReader { geo in
                Color.clear
                    .onAppear { windowTopInset = geo.safeAreaInsets.top }
                    .onChange(of: geo.safeAreaInsets.top) { windowTopInset = $0 }
            }
        }
        .task {
            guard Device.isPad else { return }
            for scene in UIApplication.shared.connectedScenes.compactMap({ $0 as? UIWindowScene })
            where scene.activationState == .foregroundActive {
                scene.sizeRestrictions?.minimumSize = CGSize(width: 636, height: 600)
            }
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
            page(HomeView(start: startMac,
                          press: { mac, down in startPressed(mac, down: down) },
                          zoomingID: running?.id,
                          tab: $tab, popToken: popToRoot[.macs] ?? 0,
                          pushed: pushedBinding(.macs),
                          safeTop: windowTopInset), .macs)
            page(InstallView(active: tab == .install, popToken: popToRoot[.install] ?? 0), .install)
            page(SettingsView(active: tab == .settings,
                              settled: pageOn == .settings && !pageLeaving && pageSettled,
                              popToken: popToRoot[.settings] ?? 0,
                              pushed: pushedBinding(.settings)), .settings)
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        // While a start's preview flies to the screen the page behind it fades out and
        // settles a little smaller (`pageScaled`), the way an app opening takes its
        // launcher with it. The page comes back as the session closes over it — at full
        // size, released without animation while the page is still hidden: a scale animated
        // on the close moved the hero's slot under the shrinking picture, so the picture
        // landed a hair off it, and the page's own scroll rode the scale for a jiggle.
        .opacity(pageHidden ? 0 : 1)
        .scaleEffect(pageScaled ? 0.96 : 1, anchor: .bottom)
        // The Home page blurs the version and JIT badge out as the title pins, and scales its
        // whole header — title, version and badge — up as one while the page overscrolls, so
        // nothing stands independent of the title.
        .environment(\.deskTitleCollapsed, titleCollapse)
        .environment(\.deskTitleScale, titleScale)
        .environment(\.deskPageResting, pageResting)
    }

    /// Whether the tab's stack sits on a pushed page, as a binding the page keeps current.
    private func pushedBinding(_ t: Tab) -> Binding<Bool> {
        Binding(get: { pushed[t] ?? false }, set: { pushed[t] = $0 })
    }

    /// Closes the session: the start's zoom run backwards. The Mac's saved picture takes
    /// the screen's place under the session (unseen while the session still covers it), the
    /// session fades out over it — and is gone, before the page behind comes back: the
    /// session's hiding of the status bar and the system overlays held the window's safe
    /// areas down for its whole life, and the hidden page laid out to the smaller insets.
    /// Letting the session go only at the fade's end restored the insets in front of the
    /// user, and the page behind jumped down as it re-laid. Under the zoom's picture, which
    /// covers the screen, the session is already fully faded at that mark, so it goes unseen,
    /// and the page re-lays to the restored insets while it is still invisible. Then the
    /// picture shrinks back into the hero's slot while the page fades in. A close with no
    /// preview, or with Reduce Motion, simply lets the session go — and its insets come back
    /// before the page's fade draws its first frame for the same reason.
    private func closeSession() {
        guard let mac = running, !sessionDown else { return }
        guard !reduceMotion, previewStore[mac.id] != nil,
              let picture = MacPreview.image(for: mac) else {
            previewStore.tracking = false
            // The pages' arrival is wound back while they are still hidden, and released
            // once the fade has begun, so the page fades in settling — the tab switch's
            // own arrive spring here, no flight to settle with.
            var held = Transaction()
            held.disablesAnimations = true
            withTransaction(held) { arriveHeld = true }
            running = nil
            // The page comes back as the session goes, even when there was no preview to
            // fly: a close that left `pageHidden` set hid every page behind it. Its size
            // is released here too, without animation, while the page is still hidden.
            pageScaled = false
            withAnimation(reduceMotion ? nil : DeskMotion.swap) { pageHidden = false }
            settlePage()
            Task { @MainActor in arriveHeld = false }
            return
        }
        // Under the session, which still covers the screen: unseen until it fades.
        BootFlight.shared.image = picture
        BootFlight.shared.mac = mac
        zoomOut = true
        BootFlight.shared.bounce = 1
        // The copy follows the hero slot while the page behind it settles (the store
        // publishes its frames only for a flight), and the pages' arrival is wound back
        // while they are still hidden, to run on the reveal.
        previewStore.tracking = true
        var held = Transaction()
        held.disablesAnimations = true
        withTransaction(held) { arriveHeld = true; closeArriving = true }
        withAnimation(reduceMotion ? nil : DeskMotion.give) { sessionDown = true }
        Task { @MainActor in
            try? await Task.sleep(nanoseconds: 200_000_000)
            guard BootFlight.shared.mac?.id == mac.id, sessionDown else { return }
            // Released without animation while the page is still hidden: snapping back to
            // full size there cannot be seen, and the fade below runs at full size.
            pageScaled = false
            // The session goes before the page comes back (see the doc above): the insets
            // it held down come back under the picture, and the page re-lays unseen.
            running = nil
            sessionDown = false
            // The pages' arrival: the settle was wound back while they were hidden, and
            // the release here runs it on the close's own curve — the same settle a tab
            // switch arrives with, completing as the preview shrinks home into the hero.
            arriveHeld = false
            // The zoom shrinks home over 0.32 s, on the sharp ease, with the page fading
            // in behind it and settling into place as it lands.
            withAnimation(reduceMotion ? nil : DeskMotion.zoom) {
                zoomOut = false
                pageHidden = false
            }
            settlePage()
            try? await Task.sleep(nanoseconds: 320_000_000)
            guard BootFlight.shared.mac?.id == mac.id else { return }
            // The close's bounce: the preview gives inward over an ease-out 0.2 s to 95%,
            // then the rise carries it back to full on the same ease-out over 0.2 s —
            // inside the hero's frame, never shrunk to nothing — and then the overlay
            // clears, the hero picture taking its place at the same size the frame after.
            withAnimation(reduceMotion ? nil : DeskMotion.give) { BootFlight.shared.bounce = 0.95 }
            try? await Task.sleep(nanoseconds: 200_000_000)
            guard BootFlight.shared.mac?.id == mac.id else { return }
            withAnimation(reduceMotion ? nil : DeskMotion.recover) { BootFlight.shared.bounce = 1 }
            try? await Task.sleep(nanoseconds: 200_000_000)
            guard BootFlight.shared.mac?.id == mac.id else { return }
            BootFlight.shared.mac = nil
            zoomOut = false
            BootFlight.shared.bounce = 1
            // The settle is done and the copy is on the settled slot: the store stops
            // publishing, and a later tab switch takes the tab switch's own curve again.
            previewStore.tracking = false
            closeArriving = false
        }
    }

    /// The Start button under the finger: while it is held the hero's own picture gives
    /// inward on the bounce's own ease (`DeskMotion.give`), so the lift starts the zoom
    /// from the bottom of the bounce at once (`startMac`) — it scales up the moment the
    /// finger comes off, never waiting out a give after the tap. Let go without a start
    /// (the finger slid off the button), the bounce comes back to full and the picture
    /// leaves the hero as if it was never pressed. No copy is drawn under the finger: the
    /// hero's picture gives itself, so the copy's own bezel never stands over it (two
    /// bezels at the press).
    ///
    /// The fill is instant, and safe to be: it changes `BootFlight.shared` alone, which
    /// only the flying preview and the hero picture observe — the root's state, under the
    /// pressed button, is untouched, and a change there in the same frames as the touch-up
    /// was what swallowed a quick tap's action.
    private func startPressed(_ mac: VirtualMac, down: Bool) {
        if down {
            guard running == nil, BootFlight.shared.mac == nil,
                  BootFlight.shared.pressed == nil else { return }
            let image = MacPreview.image(for: mac)
            guard !reduceMotion, image != nil, previewStore[mac.id] != nil else { return }
            BootFlight.shared.bounce = 1
            BootFlight.shared.image = image
            BootFlight.shared.pressed = mac
            withAnimation(reduceMotion ? nil : DeskMotion.give) { BootFlight.shared.bounce = 0.95 }
            return
        }
        // The finger left the button: a lift inside it has already started the zoom in
        // the button's own action (`startMac` takes `pressed`), so only a press that never
        // became a start comes back. Waited a tick, so the action's call lands first.
        DispatchQueue.main.async {
            guard running == nil, BootFlight.shared.pressed?.id == mac.id,
                  BootFlight.shared.mac == nil, !zoomOut, !startPending else { return }
            withAnimation(reduceMotion ? nil : DeskMotion.recover) { BootFlight.shared.bounce = 1 }
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.2) {
                guard running == nil, BootFlight.shared.pressed?.id == mac.id,
                      BootFlight.shared.mac == nil, !zoomOut, !startPending else { return }
                BootFlight.shared.pressed = nil
                BootFlight.shared.bounce = 1
            }
        }
    }

    /// The start's opening: the hero's preview flies from its place in the card to cover the
    /// screen — the same picture, growing out of the geometry it had — while the page behind
    /// it fades out and settles a little smaller. Near the end the copy fades into black, and
    /// the session takes over, black with "Mac is starting". Nothing covers the page but the
    /// flying preview and the black it carries with it. The copy leaves from the hero
    /// picture's own rectangle wherever the page currently sits — there is no scroll to the
    /// top first. Without a preview to fly, or with Reduce Motion, the session opens with
    /// its own fade-in.
    private func startMac(_ mac: VirtualMac) {
        guard running == nil else { return }
        // A start takes the sky over: whatever a close left behind — its frame tracking,
        // its settle's curve — is wound back here, so the flight runs on the start's own
        // terms even when the close's task never reached its end.
        previewStore.tracking = false
        closeArriving = false
        // The Start button was held: the hero's picture has already given inward under the
        // finger (`startPressed`), so the copy takes the hero's place at that bottom and
        // the zoom picks up from it the moment it lifts — it scales up at once, with no
        // give to wait out after the tap. The press's hold ends here.
        if BootFlight.shared.pressed?.id == mac.id, BootFlight.shared.mac == nil, !zoomOut {
            let image = MacPreview.image(for: mac)
            if reduceMotion || image == nil || previewStore[mac.id] == nil {
                // The preview cannot fly after all: the bounce comes back and the start
                // falls to the plain path below.
                BootFlight.shared.pressed = nil
                BootFlight.shared.bounce = 1
            } else {
                // The page may still be settling from a close the start interrupted: the
                // copy's frame is measured on the hero, and only a hero at rest measures
                // true. The give is stale by the time the page is home, though — a hero's
                // picture held at its bottom for a third of a second reads as the preview
                // sitting low — so while the settle runs, the picture rises back to full
                // and the copy takes a full-size place. On a resting page the give is
                // fresh, and the zoom picks up from its bottom as designed.
                if !pageResting {
                    withAnimation(reduceMotion ? nil : DeskMotion.recover) {
                        BootFlight.shared.bounce = 1
                    }
                }
                // The action's own start is under way: the press's recovery must not clear
                // this flight while it runs (`startPending`).
                startPending = true
                Task { @MainActor in
                    while !pageResting, !Task.isCancelled {
                        try? await Task.sleep(nanoseconds: 33_000_000)
                    }
                    guard BootFlight.shared.mac == nil,
                          BootFlight.shared.pressed?.id == mac.id else { return }
                    BootFlight.shared.image = MacPreview.image(for: mac)
                    BootFlight.shared.mac = mac
                    BootFlight.shared.pressed = nil
                    // Born with `zoomOut` already true, the copy would come in covering
                    // the screen with no zoom left to run: the flight's curve needs a
                    // render at the hero's own place to carry, so the copy's turn ends
                    // before the zoom's begins.
                    try? await Task.sleep(nanoseconds: 33_000_000)
                    guard BootFlight.shared.mac?.id == mac.id else { return }
                    flyStart(mac)
                }
                return
            }
        }
        guard BootFlight.shared.mac == nil else { return }
        // No flight: nothing follows the slot (see `flyStart`).
        previewStore.tracking = false
        let image = MacPreview.image(for: mac)
        guard !reduceMotion, image != nil, previewStore[mac.id] != nil else {
            // No preview to fly (or Reduce Motion): the session opens with its own fade-in.
            // The page and the pill are hidden first so `pageHidden` means one thing —
            // a session is up — and the pill fades back in with the page when it closes
            // (`closeSession`), instead of staying lit under the fade-in and popping
            // through the close ahead of the page.
            withAnimation(reduceMotion ? nil : DeskMotion.swap) {
                running = mac
                if !reduceMotion {
                    pageHidden = true
                    pageScaled = true
                }
            }
            return
        }
        // A start with no press before it (a dialog's own button, say): the copy takes
        // the hero's place in the same frame it is asked for, at the hero's own size — no
        // jump — then gives inward: an ease-out 0.2 s carries it down to 97% inside the
        // hero's frame, and the zoom picks up from the bottom of it — the bounce's rise to
        // full (ease-out 0.2 s) runs with the start of the scale up (0.32 s, the sharp
        // ease: slow for its first 0.13 s, quick through the middle and slow to its end),
        // while the page fades out and settles smaller behind. The bounce is 0.4 s in all
        // (0.2 + 0.2), a light breath rather than a stiff flinch; one movement start to
        // finish, with no pause at 95% and none at full size.
        BootFlight.shared.bounce = 1
        BootFlight.shared.image = image
        BootFlight.shared.mac = mac
        // The action's own start is under way: the press's recovery must not clear this
        // flight while the give runs (`startPending`).
        startPending = true
        withAnimation(reduceMotion ? nil : DeskMotion.give) { BootFlight.shared.bounce = 0.95 }
        Task { @MainActor in
            // The give takes 0.2 s; the zoom begins from the bottom of it, the rise back
            // to full with it.
            try? await Task.sleep(nanoseconds: 200_000_000)
            guard BootFlight.shared.mac?.id == mac.id else {
                startPending = false
                return
            }
            flyStart(mac)
        }
    }

    /// The zoom from the bounce's bottom: the flight to the screen with the bounce's rise
    /// to full, the page fading out and settling smaller behind, then the session under
    /// the black and the overlay cleared.
    private func flyStart(_ mac: VirtualMac) {
        // A start's copy leaves from a frozen frame: the store stops publishing (a close
        // may have left it tracking), so the page's fade-out and settle-behind cannot
        // move the place the copy grows out of.
        previewStore.tracking = false
        // The zoom's own curve, carried by the flip itself: the zoom's position, scale
        // and corners ride this transaction, and the animatable modifiers that draw the
        // scale and corners carry the same curve on their own changes too (`BootZoom`,
        // `BootZoomScreenCorner`) — the scale up takes 0.32 s.
        withAnimation(reduceMotion ? nil : DeskMotion.zoom) { zoomOut = true }
        withAnimation(reduceMotion ? nil : DeskMotion.recover) { BootFlight.shared.bounce = 1 }
        withAnimation(reduceMotion ? nil : DeskMotion.zoom.delay(0.08)) {
            pageHidden = true
            pageScaled = true
        }
        Task { @MainActor in
            // The zoom (0.32 s) and the page's fade behind it (80 ms later): the flight
            // is landed, the black it fades into is on screen, and the session can open
            // under it unseen.
            try? await Task.sleep(nanoseconds: 400_000_000)
            guard BootFlight.shared.mac?.id == mac.id else {
                startPending = false
                return
            }
            // The black the picture faded into is on screen: the session opens under it,
            // and the copy leaves only once the session has drawn its own black, so no
            // crossfade can show the page between the two.
            running = mac
            try? await Task.sleep(nanoseconds: 80_000_000)
            guard BootFlight.shared.mac?.id == mac.id else { return }
            startPending = false
            BootFlight.shared.mac = nil
            zoomOut = false
            BootFlight.shared.bounce = 1
        }
    }

    /// The start's flying preview: it leaves from the hero picture's own rectangle in the
    /// window — the same picture at the same size and corner radius — and grows, without
    /// ever changing its aspect, until it covers the screen. Only the picture itself
    /// fades to black: the device's outline rides outside both and stays a sharp black
    /// frame around it all the way up, while the corner the picture is clipped to travels
    /// from the hero's 18 points to the host screen's own radius, so the shape it hands
    /// over to the session is the device's screen (`BootZoom`). Always in the stack, and
    /// drawn from `BootFlight.shared` (`BootZoomOverlay`): the press-down that fills it
    /// re-renders the overlay alone, nothing under the pressed button.
    private var bootZoomOverlay: some View {
        BootZoomOverlay(zoomOut: zoomOut, frames: previewStore)
    }

    /// One tab's page, kept alive so its state survives a switch. It fades in with the same
    /// spring the Home page arrives with, and comes up from 0.9 while it does. The scale is
    /// anchored at the top-left and the page's frame is made larger by the same scale, so
    /// the scaled page draws out of its bounds and still renders the whole slot: nothing at
    /// the bottom of the screen is left bare until the settle finishes, on a phone as on an
    /// iPad. The column caps at the slot's own width (the `deskPageWidth` environment), so
    /// descriptions keep one line wrap through the settle (`PageArrive`). The spring
    /// carries no bounce (`DeskMotion.arrive`): a bouncy one
    /// carried the scale a few points past the page's own bounds, and the lower part of
    /// the incoming view was cut off by the window's edge for a moment.
    ///
    /// Each page also carries its own full-bleed base *under* the scaling content and
    /// *outside* the scale: the page's colour runs to the window's edge at every moment
    /// of the settle, the content above it is all that moves, and the base fades with
    /// the page exactly as the page's own background always did, so the crossfade reads
    /// as it did.
    ///
    /// One motion per switch, and the top of the page is part of it from the first frame:
    /// the page's opacity and scale share the spring, and the content's own title blur
    /// (`DeskTitleBlur(active:)` inside each page) runs on *that same spring* rather than
    /// its own snappy one — two springs on the same entrance is what made the incoming
    /// view jiggle between positions before standing still, the title resolving at one
    /// speed while the page settled at another.
    private func page(_ content: some View, _ t: Tab) -> some View {
        let on = pageOn == t && !pageLeaving
        return ZStack(alignment: .topLeading) {
            // The page's colour, edge to edge: outside the scale, so the settle can
            // never bare the window's edge at the bottom. Lighter while the zoom flies,
            // as the root's own background is.
            (zoomOut ? Desk.zoomPage : Desk.page).ignoresSafeArea()
            GeometryReader { geo in
                let size = geo.size
                content
                    // The page fills its slot before the fade, so the layer always has the
                    // whole page's bounds. Its settle (0.9 up to 1, anchored top-left) fills
                    // the slot at every moment by enlarging the frame with the scale, while
                    // the column caps at the slot's own width so its descriptions do not
                    // re-wrap mid-settle (`PageArrive`, and the `deskPageWidth` environment
                    // the frame carries in). Both are one
                    // `Animatable` progress. The settle follows `pageOn`, not the pill's
                    // choice: the page arriving is the one the screen has taken, once the
                    // one leaving has gone — and on a close the settle is held back until
                    // the reveal (`arriveHeld`), then runs on the close's own curve, so the
                    // page arrives as the preview shrinks home into it.
                    .environment(\.deskPageWidth, size.width)
                    .modifier(PageArrive(t: (pageOn == t && !arriveHeld) ? 1 : 0, size: size,
                                         curve: closeArriving ? DeskMotion.closeArrive : DeskMotion.arrive))
            }
        }
        // The page is on only while it is the one shown and not fading out: `switchPage`
        // fades the page leaving to nothing first, and the chosen one takes its place
        // exactly then — the two never overlap, so no page is drawn over another that
        // is still fading out.
        .opacity(on ? 1 : 0)
        .allowsHitTesting(on)
        .accessibilityHidden(!on)
        .tint(Desk.accentLight)
    }

    /// Switches the page the pill asked for: the page leaving fades to nothing over
    /// `easeIn` (0.2 s) first, and the page coming takes the slot exactly when it has
    /// — the settle (`PageArrive`) and the fade, on the page's own spring — so the view
    /// change lands as the previous page reached zero, and the new page never appears
    /// over the one still fading out. Back to the page still on, the leave is called
    /// off and the page comes back the way it rests. Reduce Motion swaps at once.
    private func switchPage(to new: Tab) {
        pageSwitch?.cancel()
        pageSwitch = nil
        pageSettle?.cancel()
        pageSettle = nil
        guard new != pageOn else {
            if pageLeaving {
                pageSettled = reduceMotion
                withAnimation(reduceMotion ? nil : DeskMotion.arrive) {
                    pageLeaving = false
                    titleOpacity = 1
                }
                if !reduceMotion { settlePage() }
            }
            return
        }
        guard !reduceMotion else {
            if let title = pageInfo[pageKey(for: new)]?.title { shownTitle = title }
            pageOn = new
            pageLeaving = false
            titleOpacity = 1
            pageSettled = true
            // The arriving page re-lays out at its top (the settle's frame change), so its
            // title stands at rest: reading the page's old offset here pinned the title for a
            // moment and then bounced it back to idle as the view reset.
            titlePinned = false
            return
        }
        pageSettled = false
        withAnimation(DeskMotion.dismiss) {
            pageLeaving = true
            titleOpacity = 0
        }
        pageSwitch = Task { @MainActor in
            try? await Task.sleep(nanoseconds: 200_000_000)
            guard !Task.isCancelled else { return }
            // The arriving page re-lays out at its top (the settle's frame change), so its
            // title stands at rest: reading the page's old offset here pinned the title for
            // a moment and then bounced it back to idle as the view reset. The page arrives
            // back at rest before it fades in, while the title is still at opacity 0, so the
            // pin is dropped without animation and no move shows as the title appears.
            titlePinned = false
            // The title's words swap now, while it is still at opacity 0 and outside the
            // arrival's animation, so the change is never animated and no frame shows both
            // titles — the page's settle and the new title's fade then run together.
            if let title = pageInfo[pageKey(for: new)]?.title { shownTitle = title }
            withAnimation(DeskMotion.arrive) {
                pageOn = new
                pageLeaving = false
                titleOpacity = 1
            }
            settlePage()
        }
    }

    /// The page has started its arrival spring (`DeskMotion.arrive`, 0.42 s): mark it
    /// settled just past the spring, the same 0.45 s the Details page waits, so a value
    /// that changes as the page comes up never rolls under the bring-up animation.
    private func settlePage() {
        pageSettle?.cancel()
        pageSettle = Task { @MainActor in
            try? await Task.sleep(nanoseconds: 450_000_000)
            guard !Task.isCancelled else { return }
            pageSettled = true
        }
    }

    /// The JIT screen the root itself shows: the coordinator's busy, stood down while the
    /// setup walkthrough is up — the walkthrough's own overlay covers that, and the
    /// coordinator's busy runs its steps too, so blurring the page with every step made
    /// the content under the sheet breathe: the Start button dancing in and out of focus.
    private var jitScreenUp: Bool { jit.busy && !jit.showSetup }

    /// Whether the pages are at their rest scale and visible: the only state a scroll
    /// reading is true in. The page scales out of rest for a session's sake — `pageHidden`
    /// for a session and a flight's fade, `zoomOut` for the flights, `arriveHeld` for the
    /// settle's hold, `closeArriving` for a close's settle, `pageSettled` for a tab
    /// switch's — and the header reads nothing while any of them holds.
    private var pageResting: Bool {
        !pageHidden && !zoomOut && !arriveHeld && !closeArriving && pageSettled
    }

    /// Whether the scroll edge is covered up: while the visible tab's stack sits on a
    /// pushed page (machine settings, Keyboard, Engine settings), the edge would draw over
    /// that page's navigation bar — the back button with it — so it stands down. Read
    /// from the page on screen, so the edge stays with the page it belongs to until the
    /// switch has landed.
    private var edgeCovered: Bool { pushed[pageOn] ?? false }

    /// The tab page on show: its title and scroll offset are the ones it reported.
    private var pageKey: String { pageKey(for: pageOn) }

    private func pageKey(for tab: Tab) -> String {
        switch tab {
        case .macs: return "macs"
        case .install: return "install"
        case .settings: return "settings"
        }
    }

    /// How far the page's title has scrolled, in collapse-travel units: negative while the page
    /// overscrolls down past its top, 0 at rest, 1 at its pinned place. Only the overscroll reads
    /// it continuously; the pin itself is a state at the threshold (`titlePinned`).
    private var titleScroll: CGFloat {
        (pageInfo[pageKey]?.offset ?? 0) / Desk.titleCollapse
    }

    /// How far the title has collapsed: 0 at its rest state, 1 once pinned. Driven by the pin
    /// threshold (`titlePinned`), not the scroll offset, so the top edge's height eases between
    /// its two states.
    private var titleCollapse: CGFloat {
        titlePinned ? 1 : 0
    }

    /// The title's own scale: `Desk.titleScale`, the pinned or resting scale, with the
    /// overscroll's growth spread across a long pull while the page is dragged down past
    /// its top.
    private var titleScale: CGFloat {
        Desk.titleScale(pinned: titlePinned, offset: pageInfo[pageKey]?.offset ?? 0)
    }

    /// The page's title at the top of the screen: it holds its large rest state until the page has
    /// scrolled half its collapse travel, then eases to its pinned state — 10 points below the
    /// tabs on iPad, 10 below the safe area on iPhone, shrunk to 49% and centred — and stays
    /// there. It never follows the scroll point by point; only the overscroll still carries it
    /// down with the page and grows it slightly, grown upward from the header's bottom (the same
    /// anchor the page scales its whole header with, so it stays on the version and JIT badge
    /// beside it). The pages draw their own titles at rest; this copy sits unseen on the same
    /// place and takes the travelling title's path over at the pin — the fold reports the
    /// threshold the frame the pin flips, so both copies start the spring from the same place —
    /// and gives it back the same way when the pin lets go. Drawn over everything the page
    /// scrolls under: above the scroll edge, and above a start's preview.
    private var pageTitle: some View {
        let raw = titleScroll
        let overscroll = min(raw, 0)
        // The place the copy starts the pin's spring from: the pin flips the moment the
        // fold reports the threshold, so half the travel is already behind the title —
        // starting here, the copy continues the page title's travel instead of jumping
        // to its end.
        let carried = titlePinned ? CGFloat(1) : max(min(raw, 1), 0)
        let centered: CGFloat = titlePinned ? 1 : 0
        let scale = titleScale
        // The page's whole header — the title alone on Install and Settings, the title with
        // its version and JIT badge on Home — so the overscroll's growth rises from the
        // header's bottom, the anchor the page scales that header with; anchored at the
        // title's own top, it grew down over the version beside it.
        let block = titleBlock[pageKey] ?? titleSize.height
        let lift = raw < 0 ? block * (scale - 1) : 0
        let top = Desk.pageTop - Desk.titleCollapse * carried
            - Desk.titleCollapse * overscroll - lift
        return GeometryReader { geo in
            let column = min(geo.size.width, 680)
            let leading = (geo.size.width - column) / 2 + 24
            let middle = (geo.size.width - titleSize.width * scale) / 2
            let x = leading + (middle - leading) * centered
            Text(shownTitle)
                .font(.system(.largeTitle, design: .rounded, weight: .bold))
                .foregroundStyle(Desk.text)
                .lineLimit(1)
                .contentTransition(.identity)
                .fixedSize()
                // The handover's own switch, and nothing else: it flips in the same frame
                // the page's copy lets go (its own `transaction`), so one title is on
                // screen through the pin and the let-go both. The travel, the scale and
                // the centring ride the pin spring outside it.
                .opacity(titlePinned ? 1 : 0)
                .transaction { $0.animation = nil }
                .background {
                    GeometryReader { proxy in
                        Color.clear.preference(key: DeskTitleSizeKey.self, value: proxy.size)
                    }
                }
                .scaleEffect(scale, anchor: .topLeading)
                .offset(x: x, y: top)
        }
        .onPreferenceChange(DeskTitleSizeKey.self) { size in
            if size.width > 0 { titleSize = size }
        }
        .blur(radius: reduceMotion ? 0 : 12 * (1 - titleOpacity))
        // A start's preview flight hides the title the way its own page does: the large
        // title fades and scales down with the page behind the preview, while a pinned
        // mini title leaves upward with the tab pill it sits under — and comes back down
        // with it on a close. These hide it over a pushed page and through a tab switch
        // too, on their own animations.
        .opacity((edgeCovered || (pageHidden && !(zoomOut && titlePinned))) ? 0 : titleOpacity)
        .scaleEffect(pageScaled && !(zoomOut && titlePinned) ? 0.96 : 1, anchor: .bottom)
        .offset(y: zoomOut && titlePinned ? -Desk.zoomHide : 0)
        .allowsHitTesting(false)
        .accessibilityHidden(!titlePinned)
    }

    /// The page colour the top and bottom edges share: 96% of the page at the very top, fading
    /// from the first pixel down to nothing at its bottom — the fade starts at 0%, with no flat
    /// hold — so content scrolling under a pinned title dissolves into the page from the top and
    /// the title stays readable over it.
    private var edgeGradient: LinearGradient {
        // The page's colour while the zoom flies, as the page's own is.
        let page = zoomOut ? Desk.zoomPage : Desk.page
        return LinearGradient(stops: [
            .init(color: page.opacity(0.96), location: 0),
            .init(color: page.opacity(0), location: 1),
        ], startPoint: .top, endPoint: .bottom)
    }

    /// The scroll edge under the pill: the page's own colour runs from the top down, so content
    /// sliding under the pill dissolves into the page. Its height grows from 96 to 160 as the
    /// title collapses and pins below the pill, so the pinned title stays readable over the
    /// content scrolling under it. The gradient alone shades it; there is no blur. iPad only:
    /// on iPhone the pill floats at the bottom, and its own edge is `bottomEdge`.
    ///
    /// Root chrome, independent of the pages: it sits in the root's own stack beside
    /// the pill, outside `pages` entirely, so no page scale and no page transaction
    /// can move it. Its only motions are its own — fading with the page while a start
    /// flies (`pageHidden`), and standing down over a pushed page (`edgeCovered`).
    private var scrollEdge: some View {
        edgeGradient
            .frame(height: Desk.edgeHeight + (Desk.edgePinnedHeight - Desk.edgeHeight) * titleCollapse)
            .frame(maxWidth: .infinity, alignment: .leading)
            .ignoresSafeArea(edges: .top)
            .opacity((edgeCovered || pageHidden) ? 0 : 1)
            .animation(reduceMotion ? nil : DeskMotion.panel, value: edgeCovered)
            .animation(reduceMotion ? nil : DeskMotion.zoom.delay(0.08), value: pageHidden)
            .allowsHitTesting(false)
    }

    /// The secondary edge at the top of the pages on iPhone: the iPad's scroll edge at this end,
    /// hidden at the top of a page and fading in as the title collapses, growing taller behind
    /// it to keep the pinned title readable over content scrolling under it. The tabs stay at
    /// the bottom with `bottomEdge` behind them, unchanged.
    private var topEdge: some View {
        edgeGradient
            .frame(height: Desk.edgeHeight + (Desk.edgePinnedHeight - Desk.edgeHeight) * titleCollapse)
            .frame(maxWidth: .infinity, alignment: .leading)
            .ignoresSafeArea(edges: .top)
            .opacity((edgeCovered || pageHidden) ? 0 : titleCollapse)
            .allowsHitTesting(false)
    }

    /// The scroll edge behind the pill on iPhone: the page's own colour runs from 80% at
    /// the very bottom up to nothing, so content scrolling under the pill dissolves
    /// into the page as it does at the iPad's edge. Root chrome beside the pill — drawn
    /// over the pages, under the pill itself — and bottom-anchored at the window's bottom
    /// edge: the stack is full-bleed, as the pages' own colour is, so the wash covers the
    /// pill's whole band and runs 18 points above it. The gradient alone shades it, with
    /// no blur.
    private var bottomEdge: some View {
        // The page's colour while the zoom flies, as the page's own is.
        let page = zoomOut ? Desk.zoomPage : Desk.page
        return LinearGradient(stops: [
            .init(color: page.opacity(0.8), location: 0),
            .init(color: page.opacity(0), location: 1),
        ], startPoint: .bottom, endPoint: .top)
        .frame(height: 96)
        .frame(maxWidth: .infinity, alignment: .leading)
        .opacity(pageHidden ? 0 : 1)
        .animation(reduceMotion ? nil : DeskMotion.zoom.delay(0.08), value: pageHidden)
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
    ///
    /// Its colours come from the accent blend the Home page publishes while a swap
    /// flies (`accentBlend`): the pill lives outside the page, reading the recorded
    /// glow directly, so without the blend it would wait for the landing — when the
    /// recorded glow flips — and switch instantly, while the page's Start button
    /// already fade-switches. With it, the pill's label and highlight travel with the
    /// flight, on the same progress.
    private var tabBar: some View {
        TabPill(tab: $tab, reselect: { popToRoot[$0, default: 0] += 1 },
                accent: accentBlend?.accent, accentLight: accentBlend?.accentLight)
            .padding(.horizontal, 16)
            // While the preview takes the screen the pill leaves upward out of the view —
            // the zoom draws under it, never over it — fully opaque on the way up; once the
            // session is up (`pageHidden`), it is simply gone.
            .offset(y: zoomOut ? -Desk.zoomHide : 0)
            .opacity((pageHidden && !zoomOut) ? 0 : 1)
            .allowsHitTesting(!pageHidden)
            .accessibilityHidden(pageHidden)
    }
}

/// A page's settle as one animatable progress `t` — 0 at rest for a tab not on (the page
/// drawn 0.9), 1 on the tab on (full size). The frame is made larger by the scale, so the
/// scaled page renders the whole slot edge to edge at every moment of the settle — full
/// width things draw out of the rectangle and nothing at the bottom of the screen is left
/// bare until it finishes, on a phone as on an iPad. The column keeps one width
/// throughout: `deskColumn` caps at the slot's own width (the `deskPageWidth`
/// environment), so a phone's descriptions lay out once, at the phone's width, and never
/// re-wrap mid-settle, as an iPad's have never done under its 680-point cap.
/// Not private: the session's Details page arrives the same way (`SessionView`'s overlay).
struct PageArrive: ViewModifier, Animatable {
    var t: Double
    let size: CGSize
    /// The settle's curve: the tab switch's arrive spring, or — on a close — the same
    /// settle on the zoom's own length, so the page settles as the preview shrinks home.
    var curve: Animation = DeskMotion.arrive
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var animatableData: Double {
        get { t }
        set { t = newValue }
    }

    func body(content: Content) -> some View {
        let scale = 0.9 + 0.1 * CGFloat(t)
        return content
            .frame(width: size.width / scale, height: size.height / scale,
                   alignment: .topLeading)
            .scaleEffect(scale, anchor: .topLeading)
            .frame(width: size.width, height: size.height, alignment: .topLeading)
            // The same curve on the modifier that draws it, keyed to its own progress,
            // so the settle eases it whichever way the state flip arrives.
            .animation(reduceMotion ? nil : curve, value: t == 1)
    }
}

/// The start's and close's flying preview: which Mac it carries, its picture, and its
/// bounce. Held in one observed model instead of the root's state, because what fills it
/// is the Start button's press-down — and a change in the root's state while the finger
/// is still down was what swallowed a quick tap's action. The model's changes re-render
/// only the overlay that draws it (`BootZoomOverlay`); the root reads it without
/// observing, in the paths that react to it, and its own flight flags (`zoomOut`,
/// `pageHidden`, `running`) change only once the finger is up. nil at rest.
@MainActor final class BootFlight: ObservableObject {
    static let shared = BootFlight()
    /// The Mac the preview flies for: the guard every step of a start and a close reads,
    /// and the flight's own Mac. nil at rest and once the flight is done.
    @Published var mac: VirtualMac?
    /// The Start button under the finger: the preview gives inward on `bounce` while it is
    /// held, and the copy is not drawn yet — the hero's own picture gives with it, so the
    /// copy's bezel never stands over the picture's own. Set by the press, taken when the
    /// lift starts the zoom (`startMac`) or let go without one. nil at rest.
    @Published var pressed: VirtualMac?
    /// The Mac's saved picture, read when the flight is asked for.
    @Published var image: UIImage?
    /// The preview's own bounce: it gives inward (1 → 0.95 → 1, inside the hero's frame),
    /// never over 1 — the bounce scales inside, not outside. A light breath, not a flinch:
    /// 5% inward, and the give and the rise back each an ease-out over 0.2 s, so it moves
    /// at once and comes off smoothly. A start's give happens while the Start button is
    /// held (`startPressed`), so the lift starts the zoom from the bottom of the bounce
    /// at once, the rise back running with the scale up; a close gives after the zoom has
    /// shrunk home. 1 at rest.
    @Published var bounce: Double = 1
}

/// Where each hero picture sits in the window, kept without invalidating anything: the
/// preference writes land here on every scroll frame, and the flights read the box when
/// they are asked for. A state copy re-ran the whole root for every frame of a scroll to
/// keep itself current; the flights need the frames at their own moment, not the root
/// re-rendering for every scroll to hold them.
///
/// A close is the one flight whose target moves under it: the page behind the shrinking
/// copy settles into place, and the hero slot's reported rectangle moves a little every
/// frame while it does. While `tracking` is on — a close's flight only — the writes
/// publish, and the overlay follows the slot; at rest they land here silently.
final class PreviewFrameStore: ObservableObject {
    var frames: [UUID: CGRect] = [:]
    var tracking = false

    func note(_ id: UUID, _ frame: CGRect) {
        frames[id] = frame
        if tracking { objectWillChange.send() }
    }

    subscript(_ id: UUID) -> CGRect? { frames[id] }
}

/// The start's and close's flying preview, always in the stack: an empty, clear stand-in
/// while nothing flies. It draws from `BootFlight.shared` — the Mac, the picture and the
/// bounce the press-down fills — plus the root's flight flags, passed in: the model's
/// changes re-render this view alone, so filling it under a pressed Start button rebuilds
/// nothing the button's action needs, and a quick tap still lands. No fade on the way in
/// or out: the page must never show through the zoom.
private struct BootZoomOverlay: View {
    @ObservedObject private var flight = BootFlight.shared
    let zoomOut: Bool
    /// Observed only for a close's flight: the store publishes while the page behind the
    /// shrinking copy settles, and this view follows the slot it lands in. At rest the
    /// writes are silent.
    @ObservedObject var frames: PreviewFrameStore
    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        ZStack {
            previewCopy
                // No fade on the way in or out: the page must never show through the zoom.
                .transition(.identity)
        }
        .ignoresSafeArea()
        .allowsHitTesting(false)
        .accessibilityHidden(true)
    }

    @ViewBuilder private var previewCopy: some View {
        if let mac = flight.mac, let image = flight.image,
           let source = frames[mac.id] {
            GeometryReader { geo in
                let origin = geo.frame(in: .global).origin
                // The hero picture's rectangle in this overlay's own space, wherever the
                // window's safe areas put the overlay's edges.
                let start = source.offsetBy(dx: -origin.x, dy: -origin.y)
                let screen = CGRect(origin: .zero, size: geo.size)
                // The outer frame's bezel: the picture is the screen inside it, so the
                // bezel is round the whole frame and the screen inside keeps its own
                // aspect. The screen fills the device at the end of the zoom, so the
                // frame grows enough for the *screen* to cover the display — the bezel
                // then rides off the display's edges, held all the way through the zoom
                // rather than faded away in the middle of it.
                let band = PreviewBezel.width(for: start.width)
                let innerWidth = start.width - 2 * band
                let innerHeight = start.height - 2 * band
                let innerCorner = max(PreviewBezel.corner(for: start.width) - band, 0)
                // The scale that covers the screen from the hero's own centre: the copy
                // grows where the hero sits, never sliding to the screen's middle — a
                // scrolled hero zooms from where it is, on the page and on the screen
                // alike. The cover is the inner screen's own reach past both edges (the
                // bezel outside it rides off with the frame), wherever the centre stands.
                let grow = max(2 * max(start.midX, screen.width - start.midX) / max(innerWidth, 1),
                               2 * max(start.midY, screen.height - start.midY) / max(innerHeight, 1))
                ZStack {
                    Color.black
                    ZStack {
                        Image(uiImage: image)
                            .resizable()
                            .scaledToFill()
                            .frame(width: innerWidth, height: innerHeight)
                            // The blur applies to the picture alone, in dark mode: the clip
                            // below (`BootZoomScreenCorner` on this stack) holds it at the
                            // picture's own edge, so the bezel — the black band outside —
                            // stays a sharp frame round a dissolving picture. In light mode
                            // there is none: the picture fades into the session's black
                            // either way.
                            .blur(radius: zoomOut && colorScheme == .dark ? 20 : 0)
                        // The session's own black the picture fades into, under the bezel
                        // and clipped with the screen: the outline is never blackened by
                        // it — it is already black, and stays round the fading picture to
                        // the end. It stays black, not lightening toward the app's page
                        // (16): the fade leaves a black screen, like a device turned off,
                        // where a grey behind it read as the app's page rather than the
                        // session's black still to open.
                        Color.black
                            .opacity(zoomOut ? 1 : 0)
                            // Faded in with the zoom's own sharp ease-in-out, 0.02 s in,
                            // and opaque as the flight ends — the preview fades out with
                            // it, and the session opens under the black unseen. Reduce
                            // Motion simply shows it.
                            .animation(reduceMotion ? nil : DeskMotion.zoom.delay(0.02), value: zoomOut)
                    }
                    .frame(width: innerWidth, height: innerHeight)
                    // The screen inside the bezel is clipped to the same travelling corner
                    // the frame is (`BootZoomScreenCorner`): at rest the hero's own, at the
                    // end the host screen's, so the picture's corners grow with the zoom
                    // instead of holding the hero's while the frame around them travels.
                    .modifier(BootZoomScreenCorner(t: zoomOut ? 1 : 0,
                                                   startCorner: innerCorner,
                                                   endCorner: Device.screenCornerRadius))
                    .animation(reduceMotion ? nil : DeskMotion.zoom, value: zoomOut)
                }
                .frame(width: start.width, height: start.height)
                .modifier(BootZoom(t: zoomOut ? 1 : 0,
                                   endCorner: Device.screenCornerRadius,
                                   band: band, innerCorner: innerCorner, grow: grow,
                                   glow: DeskGlow.shared.color(for: mac)))
                // The bounce: the preview gives inward (1 → 0.95 → 1) inside the hero's
                // frame — never over 1, never scaled outside it — a 5% breath, and
                // its rise runs with the zoom: a start's scale up picks up from the bottom
                // of the give, a close's gives after the zoom has shrunk home. Scaled
                // about the picture's centre, before it is placed.
                .scaleEffect(flight.bounce)
                // The copy's centre never moves: the zoom is a scale about the hero's own
                // place, overflowing the screen wherever the hero sits relative to it. A
                // centre that travelled to the screen's middle is what made a scrolled
                // hero's zoom read as flying from the top of the page.
                .position(x: start.midX, y: start.midY)
                // The close's chase: while the page behind the shrinking copy settles into
                // place, the hero slot's reported rectangle moves a little every frame, and
                // each new target is chased on a short linear run — the zoom's own curve
                // below carries the travel, this only follows the target, so the copy is on
                // the settled slot the frame the settle ends and the hero picture takes its
                // place without a jump. Held for every other flight: on a start the copy's
                // first layout can report its place a frame late, and with this animation
                // live that correction becomes a glide the zoom then picks up from — the
                // whole flight shifted. `tracking` is a close's flight alone.
                .animation(reduceMotion || zoomOut || !frames.tracking
                           ? nil : .linear(duration: 0.05), value: start)
                // One motion, from the picture's place to the screen: the scale and the
                // corner ride this one curve over 0.32 s, about the hero's own centre.
                // The picture's frame is fixed at its own size, so nothing re-lays itself
                // out inside the zoom. Reduce Motion drops the run.
                .animation(reduceMotion ? nil : DeskMotion.zoom, value: zoomOut)
            }
        }
    }
}

/// The start's zoom as one animatable progress `t` — 0 at the hero's place, 1 with the
/// screen filling the display — so the scale and the corner the frame is clipped to are
/// driven together, and the frame's bezel hairline rides the same travelling corner. The
/// corner is laid out in the frame's own (pre-scale) points: the wanted
/// on-screen screen corner at `t` is divided by the scale at `t`, then the bezel's band is
/// added outside it, so the rendered outer corner goes from the hero frame's own to the
/// display's screen corner plus the bezel that has ridden off its edge. The zoom runs
/// backwards on a close too (`t` 1 → 0). The bezel stays part of the frame all the way: a
/// fade would empty it mid-flight, and the screen's own growth carries it off the display
/// instead.
private struct BootZoom: ViewModifier, Animatable {
    var t: Double
    let endCorner: CGFloat
    let band: CGFloat
    let innerCorner: CGFloat
    let grow: CGFloat
    /// The light this Mac's screen throws, tagging the screen it last showed: the glow
    /// behind the flying preview is its own, so the scale and the bounce carry it — it
    /// never stands at the hero waiting for the preview to come back.
    let glow: Color
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var animatableData: Double {
        get { t }
        set { t = newValue }
    }

    func body(content: Content) -> some View {
        let scale = 1 + (grow - 1) * CGFloat(t)
        let inner = innerCorner + (endCorner - innerCorner) * CGFloat(t)
        let corner = inner / scale + band
        return content
            // The bezel's own hairline rides the travelling corner with the clip: it sat on
            // a shape fixed at the hero's corner once, and the travelling clip cut its
            // corners away as the zoom grew. The stroke is thinned by the scale, so the
            // hairline it renders stays a hairline while the frame grows.
            .overlay {
                RoundedRectangle(cornerRadius: corner, style: .continuous)
                    .strokeBorder(Desk.hairline, lineWidth: max(0.5 / scale, 0.25))
            }
            .clipShape(RoundedRectangle(cornerRadius: corner, style: .continuous))
            // The screen's own light travels with the picture: behind the frame and outside
            // its clip, then scaled with the zoom (and the bounce outside it), from the
            // hero's own glow to the full screen — it does not stand in the empty slot
            // while the preview is away.
            .background {
                if !DeskGlow.throwsNoLight(glow) {
                    RoundedRectangle(cornerRadius: 26, style: .continuous)
                        .fill(glow.opacity(0.2))
                        .blur(radius: 52)
                        .padding(-24)
                }
            }
            .scaleEffect(scale)
            // The flight's own curve, on the modifiers that draw it: the scale and the
            // corner are this modifier's animatable data, and the change is animated here
            // too, so the flight eases over 0.32 s whichever way the state flip arrives —
            // an update without a transaction cannot leave it travelling straight and
            // snapping home. Reduce Motion drops the run.
            .animation(reduceMotion ? nil : DeskMotion.zoom, value: t == 1)
    }
}

/// The screen inside the flying frame, clipped to the same corner the frame travels
/// (`BootZoom`): the screen's own corner as the hero had it at rest, the host screen's at
/// the end, on the same one curve the frame's scale and corner ride. A clip fixed at the
/// hero's corner was what held the picture square while the frame around it grew.
private struct BootZoomScreenCorner: ViewModifier, Animatable {
    var t: Double
    let startCorner: CGFloat
    let endCorner: CGFloat
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var animatableData: Double {
        get { t }
        set { t = newValue }
    }

    func body(content: Content) -> some View {
        content
            .clipShape(RoundedRectangle(cornerRadius: startCorner + (endCorner - startCorner) * CGFloat(t),
                                        style: .continuous))
            // The same curve the frame's own clip rides (`BootZoom`), attached to the
            // clip it draws, so the screen's corner eases with the rest of the flight over
            // 0.32 s. Reduce Motion drops the run.
            .animation(reduceMotion ? nil : DeskMotion.zoom, value: t == 1)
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
    /// The accent pair to draw in while a swap blends (published by the Home page, in
    /// `tabBar`): the label and highlight fade-switch with the Start button during the
    /// flight instead of waiting for the recorded glow to flip at the landing. Nil at
    /// rest: the recorded glow's accent, as always. The blend arrives as the flight's
    /// final colours in one shot, so both run the change themselves on the flight's own
    /// curve — see the two `.animation(value: accentLight)`s in `body`.
    var accent: Color? = nil
    var accentLight: Color? = nil
    /// Where each pill sits, in the bar's own space, and how far across it a finger is.
    @State private var frames: [RootView.Tab: CGRect] = [:]
    /// The slab as it is drawn: the hand's own rect while it is down, set at each move
    /// unanimated (`dragging` gates the slab's animation off), and on the lift it lerps
    /// home to the chosen pill's rect on the panel spring — never the snap the release
    /// gave when the riding rect simply fell away.
    @State private var slab: CGRect?
    /// How far the finger has travelled since it landed, in the bar's own space — and the
    /// only thing that moves the highlight: it rides this from where it stood when the
    /// finger came down, so landing on a pill away from the chosen one does not teleport
    /// the slab onto the finger, and the slab moves exactly as far as the hand does, never
    /// further. Nil at rest.
    @State private var dragTranslation: CGFloat?
    /// A finger is on the bar, before it has moved far enough to be a drag: the bar
    /// comes up as soon as it is touched, not only once the drag is recognised.
    @State private var touching = false
    /// The pill a pointer is over: its label lifts a step (symbol and words alike), any of
    /// the three, chosen or not, and comes back down as the pointer leaves. Nil at rest.
    @State private var hovered: RootView.Tab?
    /// The pill a finger is on, as the pill's own hand answers it: a press the button
    /// knows at once, where the bar's own gesture waited a second on it before it heard
    /// the hand. Nil at rest.
    @State private var pressing: RootView.Tab?
    /// Settings › Appearance's Liquid Glass: off by default. On, the bar takes the system's
    /// Liquid Glass behind it (`glassEffect`, iOS 26) in place of the thin material.
    @AppStorage(Desk.liquidGlassKey) private var liquidGlass = false
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    /// Whether the hand is driving the highlight right now.
    private var dragging: Bool { dragTranslation != nil }

    /// The tab the finger is over, by the finger's own travel — and the tab the page is on
    /// the moment the finger reaches it: a drag switches instantly, slot by slot, with no
    /// settle to wait out. Held apart from `tab` only so the anchor below can stay fixed
    /// while the page changes hands underneath it. Nil at rest.
    @State private var dragSlot: RootView.Tab?

    /// The slot the finger was over when it landed. A press alone is not a choice: the
    /// slot under the hand commits only once it has carried the finger into a different
    /// one, so a still press never switches. Nil at rest.
    @State private var dragStartSlot: RootView.Tab?

    /// The current touch's click is already answered — by a pill button's own action or
    /// by the drag's release below, whichever ran first. The drag answers the click as
    /// well because a finger that moved on its way cancels a button's tap, and the
    /// zero-distance drag has always run beside the buttons. Set at the first answer,
    /// cleared when the next touch lands.
    @State private var clickTaken = false

    /// The pill the highlight stood on when the current drag began, and its rectangle:
    /// the slab's anchor for the whole gesture. Fixed at the drag's start, however `tab`
    /// changes under it, so holding still after a switch never re-bases the slab onto the
    /// new pill — that re-basing was the teleport. Nil at rest.
    @State private var dragAnchor: CGRect?

    /// The three tabs in the pill's order: the highlight is placed between them in this order.
    private var tabs: [RootView.Tab] { [.macs, .install, .settings] }

    /// The width every iPhone pill takes, as the system tab bar's items are one width.
    /// The first try measured the widest label and equalised to it, but a label's inner
    /// width is only about 45 points, so the pills barely changed and still read as
    /// circles; the native items are wider than any of the labels. 64 is that width —
    /// every pill the same, the bar hugging the three of them.
    private static let iPhonePillWidth: CGFloat = 64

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

    /// The highlight's rectangle — the rect handed to the drawn slab (`slab`) at each move
    /// of the hand, and its target at rest: offset by exactly how far the finger
    /// has travelled and no further, and sized for the pill the finger is over. It starts
    /// from the anchor pill's own rectangle shifted by the drag's translation — position
    /// one-to-one with the hand at every point of the drag, so it can never outrun it —
    /// and its width and height blend toward the pill under the finger as the hand crosses
    /// into it, so the slab is the selected pill's size the moment the finger reaches it
    /// rather than only once the touch leaves and the anchor re-bases. The anchor is the
    /// pill the slab stood on when the drag began, fixed for the whole gesture: reading it
    /// off the live tab instead re-based the slab onto each new pill the moment a switch
    /// committed, which is the teleport seen when holding still after crossing. At rest it
    /// is the chosen tab's pill.
    ///
    /// The old placement interpolated between neighbouring pills by the finger's absolute
    /// position, which is a different mapping: between unequally spaced centres (Macs →
    /// Install is a shorter hop than Install → Settings, since the labels differ) it
    /// stretches and compresses the travel, so a finger moving from Macs toward Install
    /// was already at Settings while the hand was still over Install. Offset, not
    /// interpolation, for position: the slab is as far along as the finger is, wherever it
    /// started. Size is the one thing blended, from whichever pill the finger is leaving
    /// to whichever it is entering, by the squared fraction of the hop travelled — so it
    /// morphs during the crossing and is exactly the entered pill's size on arrival.
    ///
    /// The offset is clamped to the row the pills themselves span, so a finger that runs
    /// on past the last pill (or back past the first) parks the slab on that pill instead
    /// of carrying it out of the bar. One-to-one inside the bar; stopped at its edges.
    private var highlightRect: CGRect? {
        let base = dragAnchor ?? frames[tab]
        guard let base else { return nil }
        let travel = dragTranslation ?? 0
        guard travel != 0,
              let first = frames[tabs.first!], let last = frames[tabs.last!] else { return base }
        // Size: blend from the pill the finger is leaving toward the one it is entering,
        // by how far across the hop between their centres the hand has got. Before the
        // first crossing (and past the last pill) the hop clamps to its ends — so the
        // slab is its own size until the hand actually crosses, then exactly the new
        // pill's size on arrival, with no jump at either boundary.
        var size = base.size
        if let anchor = dragAnchor, let fraction = slotFraction(at: anchor.midX + travel) {
            let lower = min(max(Int(fraction.rounded(.down)), 0), tabs.count - 2)
            let hop = fraction - CGFloat(lower)
            let t = hop * hop * (3 - 2 * hop) // smoothstep: slow at both ends of the hop
            let a = frames[tabs[lower]]!, b = frames[tabs[lower + 1]]!
            size = CGSize(width: a.width + (b.width - a.width) * t,
                          height: a.height + (b.height - a.height) * t)
        }
        let shifted = CGRect(x: base.minX + travel, y: base.minY, width: size.width, height: size.height)
        let clampedX = min(max(shifted.minX, first.minX), last.maxX - shifted.width)
        return CGRect(x: clampedX, y: shifted.minY, width: shifted.width, height: shifted.height)
    }

    /// One pill's label. On iPad it is the floating pill the Mac's pages have always had:
    /// the symbol beside the words, a 20-point row. On iPhone it follows the system's own
    /// tab bar — icon above the words, a taller 40-point group, the three pills one equal
    /// width (`iPhonePillWidth`) so the bar hugs its items the way the native floating tab
    /// bar does, its capsules concentric with the bar round them. A pointer over any pill
    /// (chosen or not) lifts the whole label a step, and lets it back down as it leaves.
    @ViewBuilder private func pillLabel(_ t: RootView.Tab) -> some View {
        if Device.isPad {
            HStack(spacing: 6) {
                Image(systemName: t.symbol)
                Text(t.title)
                    .font(.system(size: 14, weight: .semibold))
            }
            // The symbols do not all have the same height at this size, so the Macs pill
            // was shorter than the other two and the bar's padding round it looked bigger.
            .frame(height: 20)
            .scaleEffect(hovered == t ? 1.12 : 1)
            .animation(reduceMotion ? nil : DeskMotion.press, value: hovered == t)
            // Every label is the dim ink: the chosen one's accent is drawn by the copy
            // under the highlight alone, so no pill keeps its accent once the slab left it.
            .foregroundStyle(Desk.dim)
            .padding(.horizontal, 15)
            .padding(.vertical, 6)
            // Where this pill sits, for the one highlight drawn for all three.
            .background {
                GeometryReader { geo in
                    Color.clear.preference(key: TabPillFramesKey.self,
                                           value: [t: geo.frame(in: .named("tab pill"))])
                }
            }
        } else {
            VStack(spacing: 2) {
                Image(systemName: t.symbol)
                    .font(.system(size: 21, weight: .medium))
                Text(t.title)
                    .font(.system(size: 10, weight: .semibold))
            }
            .frame(height: 40)
            .scaleEffect(hovered == t ? 1.12 : 1)
            .animation(reduceMotion ? nil : DeskMotion.press, value: hovered == t)
            .foregroundStyle(Desk.dim)
            // One width for all three, as the system's tab bar lays its items out
            // (`Self.iPhonePillWidth`), so a short label's pill no longer reads as a
            // circle beside its wider neighbours.
            .frame(width: Self.iPhonePillWidth)
            .padding(.horizontal, 16)
            .padding(.vertical, 8)
            // The bar is as wide as its three equal items — the native floating tab bar's
            // shape, not a rail across the window. The frame is still the pill's own: the
            // highlight and the accent copy are measured from it, so a capsule stays
            // concentric with the bar's.
            .background {
                GeometryReader { geo in
                    Color.clear.preference(key: TabPillFramesKey.self,
                                           value: [t: geo.frame(in: .named("tab pill"))])
                }
            }
        }
    }

    /// The accent copy of one pill, drawn over the slab and masked to it. It carries the
    /// same label layout as `pillLabel` — so the words and symbol lift together under the
    /// pointer — and on iPhone the same width and height the pill was measured at, so the
    /// copy sits exactly over the pill it colours.
    @ViewBuilder private func accentLabel(_ t: RootView.Tab) -> some View {
        if Device.isPad {
            HStack(spacing: 6) {
                Image(systemName: t.symbol)
                Text(t.title)
                    .font(.system(size: 14, weight: .semibold))
            }
            .frame(height: 20)
            .scaleEffect(hovered == t ? 1.12 : 1)
            .animation(reduceMotion ? nil : DeskMotion.press, value: hovered == t)
            .foregroundStyle(accentLight ?? Desk.accentLight)
            .padding(.horizontal, 15)
            .padding(.vertical, 6)
            .offset(x: frames[t]?.minX ?? 0, y: frames[t]?.minY ?? 0)
            // The accent follows the swap's blend on the flight's own curve, as the
            // slab's colour does above.
            .animation(dragging ? nil : DeskMotion.gated(DeskMotion.switchFly, reduceMotion: reduceMotion),
                       value: accentLight)
        } else {
            VStack(spacing: 2) {
                Image(systemName: t.symbol)
                    .font(.system(size: 21, weight: .medium))
                Text(t.title)
                    .font(.system(size: 10, weight: .semibold))
            }
            .frame(height: 40)
            .scaleEffect(hovered == t ? 1.12 : 1)
            .animation(reduceMotion ? nil : DeskMotion.press, value: hovered == t)
            .foregroundStyle(accentLight ?? Desk.accentLight)
            .padding(.horizontal, 16)
            .padding(.vertical, 8)
            .frame(width: frames[t]?.width, height: frames[t]?.height)
            .offset(x: frames[t]?.minX ?? 0, y: frames[t]?.minY ?? 0)
            .animation(dragging ? nil : DeskMotion.gated(DeskMotion.switchFly, reduceMotion: reduceMotion),
                       value: accentLight)
        }
    }

    var body: some View {
        HStack(spacing: 4) {
            ForEach(tabs, id: \.self) { t in
                Button {
                    // Pressing the tab already on: its page pops back to the top and scrolls
                    // up. A new tab: over to it, with the settle the pages arrive with. The
                    // drag's release answers the same click (`clickTaken`), so whoever runs
                    // first takes it and the other stands down.
                    guard !clickTaken else { return }
                    clickTaken = true
                    if tab == t {
                        reselect(t)
                    } else {
                        withAnimation(reduceMotion ? nil : DeskMotion.arrive) { tab = t }
                        // The slab lerps to the pill it was chosen for; its own
                        // animation modifier carries it there.
                        slab = frames[t]
                    }
                } label: {
                    // One weight for every label: a weight that stepped to semibold on the chosen
                    // tab widened it, and the hidden copy that held the width back made each
                    // pill's inner padding a different size. Colour alone says which is chosen.
                    pillLabel(t)
                }
                .buttonStyle(TabPillButtonStyle(tab: t, pressing: $pressing))
                .onContinuousHover { phase in
                    switch phase {
                    case .active:
                        if hovered != t { hovered = t }
                    case .ended:
                        if hovered == t { hovered = nil }
                    }
                }
                .accessibilityAddTraits(tab == t ? .isSelected : [])
            }
        }
        // The bar's own padding sits inside everything the bar draws and answers: the
        // capsule below covers the padding with the pills, and the gestures go on the
        // capsule — so a press on the bar's own surface, off the pills, rises the bar
        // and answers a tap as a press on a pill does, and the highlight and the pills
        // are all measured in one space.
        .padding(.vertical, 4)
        .padding(.horizontal, 4)
        // One highlight for all three, behind the labels, sliding to the tab that was
        // chosen and riding the finger between two while the bar is dragged. Never
        // animated while a finger is on the bar: it is the finger's own position there,
        // and an implicit animation on the tab would leave it trailing behind the hand.
        // It is drawn for a frame it has not landed on yet too: `tab` changes mid-drag
        // before the highlight's own state catches up, and it must not wait for that.
        // The slab is state (`slab`): the hand sets it at each move, and the lift lerps
        // it home to the chosen pill's rect — the release never snaps it back.
        //
        // Drawn first, from the padded bar: a background applied later sits further
        // back, and the material below is applied after this — behind the slab it would
        // have covered, the highlight was never seen at all.
        .background(alignment: .topLeading) {
            ZStack(alignment: .topLeading) {
                if let drawn = slab {
                    // The highlight is always the accent's own soft fill, never the
                    // background's Liquid Glass: with that on, the bar takes the system glass
                    // and the chosen pill is still marked by its colour alone.
                    Capsule()
                        .fill((accentLight ?? Desk.accentLight).opacity(0.14))
                        .frame(width: drawn.width, height: drawn.height)
                        .offset(x: drawn.minX, y: drawn.minY)
                        // Its colour rides the swap's blend: the blend arrives as the
                        // flight's final colours in one shot — a body read, not an
                        // animatable attribute — so without a run of its own the slab
                        // snapped to the incoming accent at the tap while the Start
                        // button was still travelling. The flight's own curve, gated
                        // off while a finger is on the bar: there the slab answers the
                        // hand alone, as the nil transaction above already insists.
                        .animation(dragging ? nil : DeskMotion.gated(DeskMotion.switchFly, reduceMotion: reduceMotion),
                                   value: accentLight)
                        // Its place rides the hand while the hand is down, and lerps
                        // home on the lift, on the panel spring — the same gate as the
                        // colour's, and past the same nil transaction.
                        .animation(dragging ? nil : DeskMotion.gated(DeskMotion.panel, reduceMotion: reduceMotion),
                                   value: slab)
                }
            }
            .transaction { $0.animation = nil }
            .allowsHitTesting(false)
        }
        // The thin material the session's floating controls take, so the bar reads as the same
        // surface as the rest of Henge: the page behind it blurs as it scrolls past. A grey
        // shade goes over it in light mode, or the pill vanished into the white page. Settings
        // › Appearance's Liquid Glass replaces both with the system's glass (`glassEffect`,
        // iOS 26) — off by default, and an earlier system keeps the thin material. Hit
        // testing is on, here on the whole bar: the touches this bar answers are the ones that
        // land on it, and a bar the gestures cannot see is a bar that never answers.
        // Applied after the slab, so it is drawn behind it.
        .background {
            if #available(iOS 26.0, *), liquidGlass {
                Color.clear.glassEffect(.regular, in: Capsule())
            } else {
                Capsule().fill(.thinMaterial)
                Capsule().fill(Desk.pillShade)
            }
        }
        // The accent shows only through the highlight: the labels are the dim ink always,
        // and an accent copy of each pill is drawn here, masked to the slab's own
        // capsule — so a pill's words take the accent as the slab covers them and lose
        // it as the slab leaves, instead of the chosen pill keeping its accent until
        // the tab switches under it.
        .overlay(alignment: .topLeading) {
            ZStack(alignment: .topLeading) {
                ForEach(tabs, id: \.self) { t in
                    accentLabel(t)
                }
            }
            .mask(alignment: .topLeading) {
                ZStack(alignment: .topLeading) {
                    if let drawn = slab {
                        Capsule()
                            .frame(width: drawn.width, height: drawn.height)
                            .offset(x: drawn.minX, y: drawn.minY)
                            // The mask rides the slab's own lerp, or the accent copy
                            // would leak outside it while the slab travelled home.
                            .animation(dragging ? nil : DeskMotion.gated(DeskMotion.panel, reduceMotion: reduceMotion),
                                       value: slab)
                    }
                }
                .transaction { $0.animation = nil }
            }
            .transaction { $0.animation = nil }
            .allowsHitTesting(false)
            .accessibilityHidden(true)
        }
        .contentShape(Capsule())
        .coordinateSpace(name: "tab pill")
        .animation(reduceMotion || dragging ? nil : DeskMotion.press, value: tab)
        // A drag that starts on the highlighted pill carries the highlight with the hand,
        // and the page with it: the slot under the finger becomes the tab the moment the
        // finger reaches it, no settle to wait out. A drag that starts anywhere else —
        // another pill, the bar's own padding — scrolls nothing: the highlight stays
        // where it is, the view stays put, and only the click is answered, on the lift.
        // The gestures sit on the padded capsule, as simultaneous gestures, so the buttons
        // inside still take their own taps while the bar hears the hand: a gesture on the
        // row alone ended at the row's edge and the finger outran it, and a plain gesture
        // over the buttons lost against their own presses, so the highlight only ever
        // settled once the touch let go.
        .simultaneousGesture(
            DragGesture(minimumDistance: 0, coordinateSpace: .named("tab pill"))
                .onChanged { value in
                    touching = true
                    // The touch's first sight: where the hand landed, and whether it
                    // landed on the highlighted pill — only that hand rides the
                    // highlight. The anchor is the landing's mark for the whole gesture,
                    // however the page switches underneath it.
                    if dragStartSlot == nil {
                        let landed = slot(at: value.location.x)
                        dragStartSlot = landed
                        clickTaken = false
                        if dragStartSlot == tab { dragAnchor = frames[tab] }
                    }
                    // A press anywhere else — another pill, the bar's own padding —
                    // scrolls nothing: the highlight stays on the highlighted pill, the
                    // view stays put, and only the click is answered, on the lift.
                    guard dragAnchor != nil else { return }
                    dragTranslation = value.translation.width
                    // The slab rides the hand at the hand's own speed: set at each move,
                    // and the slab's animation is gated off while the finger is down.
                    slab = highlightRect
                    // A press is not a choice. The bar only rises under a still finger —
                    // the highlight, the labels and the page stay exactly where they were;
                    // the slot under the hand commits only once it has carried the finger
                    // into a different one. A click is the button's own release, a switch
                    // mid-press is a real crossing: never the landing.
                    let under = slot(at: value.location.x)
                    if under != dragStartSlot {
                        dragSlot = under
                        commitDrag()
                    } else {
                        dragSlot = nil
                    }
                }
                .onEnded { value in
                    answerClick(at: value.location)
                    dragTranslation = nil
                    dragAnchor = nil
                    dragSlot = nil
                    dragStartSlot = nil
                    touching = false
                    // The finger is gone: the slab lerps home to the chosen pill's rect
                    // from wherever the hand left it, on the slab's own spring — the
                    // release never snaps it back.
                    slab = frames[tab]
                }
        )
        // A hand on it: the bar comes up a little, the way a control under a finger does.
        // From `touching` (the bar's own gesture) or `pressing` (the pill's button, which
        // answers the press at once — the bar's gesture waited on it before it heard the
        // hand). The scale sits outside everything the bar draws — the capsule and both
        // paddings are inside it — so the background grows with the buttons under the
        // finger instead of the labels alone.
        .scaleEffect(touching || pressing != nil ? 1.1 : 1)
        .animation(reduceMotion ? nil : DeskMotion.press, value: touching || pressing != nil)
        // The pills' own places, for the one highlight that is drawn for all three.
        .onPreferenceChange(TabPillFramesKey.self) { places in
            if !places.isEmpty {
                frames = places
                // At rest the slab follows the pills' own places as they are measured
                // again (a resize, a rotation); the hand's slab is not disturbed.
                if !dragging { slab = highlightRect }
            }
        }
        // A press readies the click only: the icon answers the hand by its own scale,
        // and the bar's press does the rest.
        .onChange(of: pressing) { _, down in
            guard let down else { return }
            clickTaken = false
        }
    }

    /// Commits the finger's slot at once: the page becomes it the moment the finger reaches
    /// it, with the pages' own appear spring — the same settle a tap takes. No waiting for
    /// the finger to rest still: a drag that crosses a pill is on that pill's page, and the
    /// slab's anchor stays where the drag began, so a switch mid-drag never moves it.
    private func commitDrag() {
        guard let dragSlot, dragSlot != tab else { return }
        withAnimation(reduceMotion ? nil : DeskMotion.arrive) { tab = dragSlot }
    }

    /// The touch's click, answered by the drag's release or the tap gesture's end —
    /// whichever sees the lift first takes it (`clickTaken`, cleared when the next touch
    /// lands): a lift over the pill the hand landed on. The highlighted pill pops its
    /// page to the top; another pill takes the page, with the settle a tap takes. The
    /// buttons inside answer a plain tap too, and stand down once the click is taken —
    /// the gesture carries it for the finger that moved on its way, which cancels a
    /// button's tap. A lift anywhere else is no click: the crossings the hand made on
    /// the way stand.
    private func answerClick(at location: CGPoint) {
        guard !clickTaken,
              let start = dragStartSlot,
              let rect = frames[start],
              rect.insetBy(dx: -6, dy: -8).contains(location),
              slot(at: location.x) == start else { return }
        clickTaken = true
        if start == tab {
            reselect(start)
        } else {
            withAnimation(reduceMotion ? nil : DeskMotion.arrive) { tab = start }
        }
    }
}

/// A pill's own press, handed to the bar: the button knows the press the moment the
/// finger lands on it — the same immediate state the minimized rows answer with — where
/// the bar's simultaneous gesture waited on the buttons, a second, before it heard the
/// hand. True at touch-down, false on the lift or as the finger leaves the pill. It only
/// lifts the bar: the label's own lift is the pointer's hover (`onContinuousHover`).
private struct TabPillButtonStyle: ButtonStyle {
    let tab: RootView.Tab
    @Binding var pressing: RootView.Tab?

    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .onChange(of: configuration.isPressed, initial: true) { _, down in
                if down {
                    pressing = tab
                } else if pressing == tab {
                    pressing = nil
                }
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
