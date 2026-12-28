import LocalAuthentication
import SwiftUI

/// A boot that failed before it ever drew, and what the user can do about it. Every kind
/// takes the same fullscreen "This Mac couldn't start" screen, each with its own
/// description: the memory failure names the room the Mac needs, a boot the engine kept
/// names the restart that starts another Mac, and a boot it released says why in the
/// engine's own words — no second card over the veil.
struct BootFailure {
    enum Kind { case memory, needsRestart, retry }
    let kind: Kind
    /// The prepare step's or the engine's own words.
    let message: String

    /// What the failed-boot screen says under its title, exclusive to this failure.
    var veilSubtext: String {
        switch kind {
        case .memory:
            return message.isEmpty
                ? "There is not room for this Mac's memory: it needs a few GB of free storage."
                : message
        case .needsRestart:
            return message.isEmpty
                ? "The guest couldn't boot, and only a restart of Henge starts another Mac."
                : "\(message)\nOnly a restart of Henge starts another Mac."
        case .retry:
            return message.isEmpty
                ? "The guest couldn't boot.\nThe reason is reported in the log."
                : message
        }
    }
}

/// Where the session's Shut down button is, in window coordinates, from whichever tool row
/// shows it: the shut-down prompt hangs its card from the one that was pressed.
private struct StopAnchorKey: PreferenceKey {
    static let defaultValue: CGRect? = nil
    static func reduce(value: inout CGRect?, nextValue: () -> CGRect?) { value = value ?? nextValue() }
}

/// How tall the shut-down prompt drew: whether the card fits below the pressed button
/// decides where it starts, and the button at a screen's bottom edge leaves no room.
private struct StopPromptHeightKey: PreferenceKey {
    static let defaultValue: CGFloat = 0
    static func reduce(value: inout CGFloat, nextValue: () -> CGFloat) { value = max(value, nextValue()) }
}

/// A running Mac. Upright, its screen sits above a trackpad; on its side the screen fills the device
/// and is its own trackpad. Zoomed in, the screen fills the device either way and follows the pointer.
/// A keyboard, trackpad or mouse attached to an iPad works throughout.
struct SessionView: View {
    let mac: VirtualMac
    let close: () -> Void

    @StateObject private var display = DisplayRouter()
    /// Whether the host window is on its side now: a Mac screen shaped like this device
    /// turns its display with it (unless it is being shown on an external display).
    @State private var hostLandscape = Device.hostLandscape
    @State private var bootFailure: BootFailure?
    @State private var state: Int32 = 0
    @State private var bootAttempt = 0
    @State private var cpusOn: Int32 = 0
    @State private var userCode = false
    @State private var blocksPerSecond: Double = 0
    @State private var framesOut: UInt64 = 0
    @State private var framesIn: UInt64 = 0
    @State private var dhcpText = "—"
    @State private var log: [String] = []
    @State private var started = Date()
    @State private var thermalState = ProcessInfo.processInfo.thermalState
    /// Whether the Details page's own title has pinned, read from its folded report: the
    /// page's top edge and pinned title are an overlay beside the scroll view, which no
    /// preference reaches, so the page passes the pin down itself.
    @State private var detailsTitlePinned = false
    @State private var bootSound = true
    @State private var bootRAM: UInt64 = 0 /* what the Mac was started with, which a save is for */
    @AppStorage("henge.cpus") private var cpus = 3 // see MacSettingsView: 3 keeps the host a core
    @State private var bootCPUs = 0
    @State private var pausing = false
    @State private var pauseWanted = false /* the Home Screen's Pause Mac, until Henge is in the foreground */
    @State private var pauseError: String?
    @State private var resumeNote: String?
    @AppStorage("henge.matchScreenColors") private var matchScreenColors = true
    @AppStorage("henge.display.brightness") private var screenBrightness = 1.0
    @AppStorage("henge.cursor.scale") private var cursorScale = Device.isPad ? 1 : 3
    @AppStorage("henge.cursor.sharp") private var sharpCursor = true
    /// Details › Pointer's cursor hiding: hidden while finger touches are used, shown again
    /// by an external mouse (read by the engine, devices/pvg_metal.m).
    @AppStorage("henge.cursor.hideTouch") private var hideTouchCursor = false
    @AppStorage(HardwareMouse.scrollSpeedKey) private var scrollSpeed = 0.1

    @State private var typing = false
    /// The window's size (the `full` the layout is built from), kept for the typing loupe's
    /// capture, which runs its own way and has no layout beside it.
    @State private var fullSize = CGSize.zero
    /// The keyboard is up because a text field in the Mac took the text, not because the person
    /// pressed the button: only that one goes away by itself when the field lets go.
    @State private var typingFromFocus = false
    @State private var zoomed = false
    /// The zoom tools as this Mac started with them: nil until it has run once. A Mac
    /// keeps the pointer it started with, and the engine stops answering for it as the Mac
    /// closes — read afresh then, the mode fell back to the default and the zoom tool
    /// came back into the row for a moment on its way out.
    @State private var zoomMode: Bool?
    @State private var showDetails = false
    /// The Details page's blurred backdrop: the booted Mac's own frame, captured from
    /// the guest framebuffer while the page is open. Nil until the first capture, so
    /// the page starts black and never shows the home preview.
    @State private var detailsBackdrop: UIImage?
    @State private var detailsBackdropTask: Task<Void, Never>?
    /// The Details page has landed: its readings roll their number swap only from here, so
    /// the ticking values never animate under the page's own arrival spring.
    @State private var detailsSettled = false
    @State private var detailsSettleTask: Task<Void, Never>?
    @State private var controlsHidden = true
    @State private var showRevealHint = false
    /// The first starts' four-finger hint waits for the boot's own screen to leave, so it
    /// never draws over "Mac is starting": set when a start begins, shown once the Mac's
    /// frames arrive.
    @State private var revealHintAfterBoot = false
    @AppStorage("henge.controls.hintsShown") private var revealHintsShown = 0
    @AppStorage(VolumeClicks.inputModeKey) private var inputMode = VolumeClicks.InputMode.touchscreen
    @AppStorage(VolumeClicks.modeKey) private var volumeMode = VolumeClicks.Mode.delayHold
    /// Once per install: macOS's moving wallpapers and aerial screen saver are video, decoded by the emulated
    /// CPUs (a phone ran about 30% faster with a still one).
    @AppStorage("henge.tips.stillWallpaperShown") private var stillWallpaperTipShown = false
    @State private var showWallpaperTip = false
    @State private var confirmStop = false
    /// Where the Shut down button that was pressed sits (window coordinates), and how tall
    /// the prompt's card last drew: the prompt hangs from that button instead of rising at
    /// the screen's bottom the way a confirmation dialog does.
    @State private var stopAnchor: CGRect?
    @State private var stopPromptHeight: CGFloat = 0
    @State private var shuttingDown = false
    @State private var shutdownTask: Task<Void, Never>?
    @State private var confirmForce = false
    /// The session is being closed from its own controls — Shut Down while the Mac was still
    /// starting, Force, or the engine's own stop — so how the Mac ended is no longer news: the
    /// failure veil and the stopped card stand down instead of flashing up under the fade, and
    /// a start still under way does not go on to boot a Mac nobody is looking at.
    @State private var closing = false
    @State private var zoomCentre = CGPoint(x: 0.5, y: 0.5) // where the zoomed view is, 0...1 of the Mac's screen
    @State private var map: UIImage?
    @State private var zoomFollowing: Task<Void, Never>?
    @State private var loupeCentre = CGPoint(x: 0.5, y: 0.5) // where the typing loupe looks, 0...1 of the Mac's screen
    @State private var loupeImage: UIImage?
    /// Whether the loupe is wanted for this keyboard: it shows once the pointer is in
    /// the lower half of the Mac's screen — the half the keyboard usually covers — or
    /// at the login screen (or where the guest reports no pointer), and stays for the
    /// rest of the keyboard: typed text parks the hidden cursor at a corner.
    @State private var loupeWanted = false
    /// Where the loupe opened: its centre read once, when the keyboard came up and the
    /// pointer still had its place, and held while the keyboard stays. While text is typed
    /// the guest parks its hidden cursor at the screen's corner, and following that word
    /// dragged the picture off to 0, 0; the loupe stands still instead.
    @State private var loupeHome: CGPoint?
    /// The loupe's slide: how far the shown piece is moved from its centre, as shares of
    /// the Mac's screen (a drag inside the loupe moves the piece, the picture moving with
    /// the finger like a map). A drag keeps the piece wherever it is scrolled to; a double
    /// tap eases it back to its place (`loupeReturnFrom`), and the keyboard closing drops
    /// the slide altogether. At the login screen it is held at zero, so the loupe only
    /// ever looks at the password box there.
    @State private var loupePan: CGSize = .zero
    /// The pan a drag began with, held by the gesture state and dropped with the finger:
    /// each drag slides the piece from where it already is — the double tap's return is
    /// the way home, and a second drag continues from the first instead of resetting the
    /// piece toward its place.
    @GestureState private var loupeDragBase: CGSize? = nil
    /// The double tap's return: the slide it starts from, and when it started, so the
    /// capture loop can ease the piece home on a fixed curve — a cubic ease-out, quick
    /// to start and settling gently on its place.
    @State private var loupeReturnFrom: CGSize?
    @State private var loupeReturnStart = Date()
    /// How long the double tap's return takes, from the tap to the piece at rest.
    private static let loupeReturnSeconds: Double = 0.4
    @State private var loupeFollowing: Task<Void, Never>?
    /// The loupe mounted: it is set and cleared animated, so its own small scale and
    /// fade play when the keyboard closes instead of the view popping out with the
    /// typing flag.
    @State private var loupeShown = false
    @State private var nativeTouch = NativeTouchSession()
    @State private var helperRunning = false
    /// The Guest Tools helper's interface version (Sharing.helperVersion): below
    /// `Sharing.touchBarHelperVersion` the installed helper predates the Touch Bar, and
    /// running the set up command again updates it.
    @State private var helperVersion: Int32 = 0
    /// The boot's veil: "Mac is starting" while the CPUs work — or the danger sign where
    /// the guest died before it ever drew, or never got under way at all — gone, together
    /// with the screen coming up, when the GPU draws its first frames. The opening itself
    /// (the preview flying to the screen) is the root's to play before this session exists.
    @State private var screenIn = false
    /// Still starting, but going nowhere: the engine says a Mac runs, yet fewer CPUs are
    /// on than the boot was given — a kernel panic's CPUs halt in the trap (one of three
    /// still "on") — and it never reaches the stopped state the danger sign waits on.
    /// Latched: once a boot is judged failed it stays failed until the screen comes up.
    @State private var bootFailed = false
    /// The veil's own entrance and exit: it rises and fades in the way the Home page
    /// arrives, and leaves just before the Mac's first frame fades in, so the two lines
    /// are never crossfaded over each other.
    @State private var veilIn = false
    @State private var veilOut = false
    @AppStorage(Sharing.sendCopiesKey) private var sendCopies = true
    /// Settings › Keyboard's Touch Bar: the Mac's own Touch Bar, streamed out of the guest
    /// by Henge Helper and drawn over the keyboard while it is up.
    @AppStorage(TouchBarRelay.settingKey) private var touchBarOn = TouchBarRelay.defaultOn
    /// Settings › Appearance's Liquid Glass: off by default. On, the floating pill takes the
    /// system's Liquid Glass behind it (`glassEffect`, iOS 26) in place of the thin material.
    @AppStorage(Desk.liquidGlassKey) private var liquidGlass = false
    /// The Touch Bar relay, observed so the loupe's room lays out again when the strip
    /// arrives and rises as soon as the bar is there.
    @ObservedObject private var touchBar = TouchBarRelay.shared
    @State private var shown = CGSize(width: 0.5, height: 0.5) // how much of the Mac's screen the zoomed view shows
    @Environment(\.scenePhase) private var scenePhase
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @Environment(\.displayScale) private var displayScale
    /// The Details page's wash reads the appearance its background takes, the way the
    /// status overlays' does (`StatusOverlay`): dark for a session, as it always is.
    @Environment(\.colorScheme) private var colorScheme


    var body: some View {
        GeometryReader { geo in
            let insets = geo.safeAreaInsets
            let full = CGSize(width: geo.size.width + insets.leading + insets.trailing,
                              height: geo.size.height + insets.top + insets.bottom)
            let landscape = full.width > full.height
            let layout = Layout(full: full, insets: insets, landscape: landscape, zoomed: zoomed, typing: typing, centre: zoomCentre, aspect: displayAspect)
            // The danger veil's show: while it is up, the input layer stands down for
            // touches, so the veil's own buttons take the taps that would otherwise land
            // on the trackpad drawn over it.
            let veilDanger = bootFailure != nil || bootFailed || state == 2 || state == 3
            ZStack(alignment: .topLeading) {
                // Pitch black in every layout — upright too: the session is the screen, and
                // the app's page (16 in dark mode) would read as a grey layer round it in
                // portrait.
                Color.black
                // One view in every layout: it holds the layer the engine draws into. The
                // boot's veil draws just above the display and *below* the input layer and
                // the cards — its wash must not sit over the session's own controls, which
                // read grey under it — and while the danger veil is up the input layer
                // stands down instead, so the veil's buttons take the touches that would
                // otherwise land on the trackpad over it. The portrait tool row sits above
                // the veil too, not below the display: below the display meant below the
                // veil as well, and the wash read the tools grey during "Mac is starting"
                // (see `uprightControls` for how the row keeps its depth all the same).
                BootDisplay(display: display, role: .device, watch: false, screenIn: screenIn,
                            stopped: state == 2 || state == 3)
                    .opacity(display.isExternal ? 0 : 1)
                    .overlay {
                        // The external display's own note stands only once the Mac is up:
                        // the boot's screen ("Mac is starting" / "This Mac couldn't start")
                        // takes its place while it is up, never drawn together with it.
                        if display.isExternal && state != 2 && !bootScreenUp {
                            VStack(spacing: 8) {
                                Image(systemName: "display").font(.largeTitle)
                                Text("Mac on external display").font(.headline)
                                Text("Use the trackpad, keyboard or a connected mouse.")
                                    .font(.subheadline)
                            }
                            .foregroundStyle(.white)
                            .multilineTextAlignment(.center)
                            .padding()
                            .accessibilityElement(children: .combine)
                        }
                    }
                    .frame(width: layout.screen.width, height: layout.screen.height)
                    .clipShape(RoundedRectangle(cornerRadius: layout.corner, style: .continuous))
                    .overlay {
                        // The faint rim marking the display's edge — the same one the
                        // keyboard's loupe wears. Not on a display that fills the device:
                        // its edge is the device's own there, and the rim would draw a
                        // line just inside it while the Mac sits idle.
                        if layout.corner > 0, !layout.fullBleed {
                            RoundedRectangle(cornerRadius: layout.corner, style: .continuous).stroke(Color.white.opacity(0.16), lineWidth: 0.5)
                        }
                    }
                    .position(x: layout.screen.midX, y: layout.screen.midY)
                bootVeil(layout.screen)
                // The portrait tool row, above the veil so the wash never greys it: the
                // row keeps its depth by a mask instead of z-order — the screen's own
                // rounded rect is cut out of the plate it travels over
                // (`uprightControls`), so the part of the row over the display is
                // invisible, exactly as if the display still covered it.
                if !layout.fillsPhone { uprightControls(layout) }
                Group {
                    if state != 2 {
                        Group {
                            if nativeTouch.ready && !display.isExternal {
                                NativeTouchSurface(imageRect: layout.screen.offsetBy(dx: -layout.touch.minX, dy: -layout.touch.minY),
                                                   revealsControls: controlsHidden,
                                                   acceptsTouches: !typing)
                            } else {
                                /* The touch screen's range is the visible screen inside the
                                   full-window touch view (imageRect, as the native touch
                                   surface above gets it), not the view itself: over the view
                                   a tap lands offset by the letterbox border. */
                                Trackpad(imageRect: layout.fillsPhone
                                    ? layout.screen.offsetBy(dx: -layout.touch.minX, dy: -layout.touch.minY) : nil,
                                    acceptsTouches: !typing)
                            }
                        }
                        .frame(width: layout.touch.width, height: layout.touch.height)
                        .position(x: layout.touch.midX, y: layout.touch.midY)
                        if inputMode == .volumeButtons && volumeMode == .intercept {
                            // The capture interaction must live in the SwiftUI hierarchy to receive
                            // the volume-button events; it passes touches through to the trackpad.
                            CaptureInteractionView()
                                .frame(maxWidth: .infinity, maxHeight: .infinity)
                                .allowsHitTesting(false)
                        }
                        if layout.fillsPhone {
                            floatingControls(layout)
                        }
                        if !bootScreenUp {
                            hints(insets: insets, width: full.width)
                        }
                    }
                }
                .allowsHitTesting(!veilDanger)
                // While the keyboard is up the touch surface sends no fingers to the Mac, so a
                // tap on the display outside the keyboard would otherwise do nothing: it puts
                // the keyboard away instead, the way tapping outside a keyboard minimizes it.
                // A tap on the loupe, the Touch Bar shelf or a card above keeps going to it.
                if typing {
                    Color.clear
                        .contentShape(Rectangle())
                        .frame(width: full.width, height: full.height)
                        .onTapGesture { typing = false }
                }
                typingLoupe(layout)
                // The Mac's Touch Bar, over the keyboard while it is up, and beside the
                // session's controls otherwise (Settings › Keyboard, on by default): the
                // popup watches the relay itself, so a new strip redraws only it. It
                // stands over the loupe, and the loupe gives way to its place
                // (`loupeRoom`): the strip is what says the screen's word while it is up,
                // the loupe what shows the screen's picture. With the controls on it
                // clears them: over the Mac's display upright (the tool row and the
                // trackpad sit below the screen), and above the floating pill, which sits
                // at a landscape window's bottom.
                if touchBarOn && pastLoginScreen && (typing || !controlsHidden) {
                    touchBarShelf(full: full, screen: layout.screen, landscape: landscape,
                                  fills: layout.fillsPhone, insets: insets)
                }
                // The stopped card brings its own spring: the session's shared one used to
                // animate every element the stop changed with it, and the screen's frame
                // and the veil moved with them.
                stoppedCard(layout)
                    .animation(reduceMotion ? nil : DeskMotion.panel, value: state == 2)
                if pausing {
                    pausingCard(full)
                        .transition(reduceMotion ? .opacity : .opacity.combined(with: .scale(scale: 0.96)))
                }
                if shuttingDown {
                    // The dim is its own layer, full-screen, and only fades: the card arrives
                    // out of focus (`deskFocus`), larger and blurred before it is seen,
                    // shrinking to its own size as it sharpens — a dim inside that would
                    // shrink from the screen's edges as it went.
                    Color.black.opacity(0.45)
                        .contentShape(Rectangle())
                        .onTapGesture {} /* nothing reaches the Mac meanwhile */
                        .frame(width: full.width, height: full.height)
                        .transition(.opacity)
                    shuttingDownCard(full)
                        .transition(reduceMotion ? .opacity : .deskFocus)
                }
                stopPrompt(layout)
                KeyboardCatcher(active: $typing).frame(width: 0, height: 0)
            }
            .frame(width: full.width, height: full.height)
            .ignoresSafeArea()
            .animation(reduceMotion ? nil : DeskMotion.panel, value: chromeMotion)
            .onReceive(NotificationCenter.default.publisher(for: Trackpad.revealTap)) { _ in
                // The row's own curve at the source: a transition takes its animation
                // from the transaction the change rides, so the rise and the hide both
                // carry `toolsRise` from here, not only from the row's own restore. The
                // shared chrome (the pill, the hints) keeps the panel spring — the
                // stack-wide `.animation` on `chromeMotion` re-asserts it for everything
                // but the row, whose transaction override stands.
                withAnimation(reduceMotion ? nil : DeskMotion.toolsRise) {
                    controlsHidden = false
                    showRevealHint = false
                    revealHintAfterBoot = false
                }
            }
            .onReceive(NotificationCenter.default.publisher(for: Sharing.controlsRequest)) { note in
                guard let hidden = note.userInfo?["hidden"] as? Bool, hidden else {
                    withAnimation(reduceMotion ? nil : DeskMotion.toolsRise) {
                        controlsHidden = false
                        showRevealHint = false
                        revealHintAfterBoot = false
                    }
                    return
                }
                if !controlsHidden { hideControls() }
            }
            .onReceive(NotificationCenter.default.publisher(for: Sharing.keyboardFocus)) { note in
                // Henge Input in the Mac says when a text field takes the text: the keyboard comes
                // up on its own, and goes when the field lets go. A keyboard the person opened
                // stays theirs: only one focus opened is closed this way.
                guard let focused = note.userInfo?["text"] as? Bool, !zoomed else { return }
                if focused {
                    guard !typing else { return }
                    typing = true
                    typingFromFocus = true
                } else if typingFromFocus {
                    typing = false
                }
            }
            .onChange(of: typing) { if !$0 { typingFromFocus = false } }
            .onChange(of: controlsHidden) { Sharing.controlsHidden = $0 }
            .onContinuousHover(coordinateSpace: .local) { phase in
                if case .active(let p) = phase { AbsolutePointer.move(to: p) }
            }
            .onAppear {
                shown = layout.shown
                fullSize = full
                AbsolutePointer.screen = display.isExternal ? nil : layout.screen
                TouchBarRelay.shared.bootStarted()
                TouchBarRelay.shared.setWanted(touchBarOn)
            }
            .onChange(of: full) { _ in fullSize = full }
            .onChange(of: landscape, initial: true) { _, isLandscape in setHostLandscape(isLandscape) }
            .onChange(of: layout.shown) { shown = $0 }
            .onChange(of: layout.screen) { AbsolutePointer.screen = display.isExternal ? nil : $0 }
            .onChange(of: full) { _ in PointerLock.set(!pointerNeeded) } // a window filling the screen, or no longer
            .onChange(of: display.isExternal) { AbsolutePointer.screen = $0 ? nil : layout.screen }
            .onChange(of: touchBarOn) { TouchBarRelay.shared.setWanted($0) }
            .onDisappear {
                AbsolutePointer.screen = nil
                TouchBarRelay.shared.setWanted(false)
            }
            // The session behind the Details page keeps its sharpness: the page's own
            // backdrop is a live system material over it (`details`), not a blur of the
            // session view (a Metal layer drops out of a SwiftUI rasterization), so
            // nothing here blurs for the page.
            // The Details page arrives the way the app's pages do: PageArrive draws it
            // from 0.9 at its top-left with its frame made larger by the same scale,
            // faded in on the page's own spring — not the sheet's slide up from the
            // bottom. Kept mounted, as a tab's page is, so the settle has a page to
            // play on; a sibling of the session's stack, so it lies in the safe area —
            // inside the stack, which ignores the safe area, its Done bar would sit
            // under the notch. Away, it answers no touches and is hidden.
            GeometryReader { page in
                details
                    .modifier(PageArrive(t: showDetails ? 1 : 0, size: page.size))
                    .onChange(of: showDetails) { _, on in
                        detailsBackdropTask?.cancel()
                        detailsBackdropTask = nil
                        detailsBackdrop = nil
                        detailsSettleTask?.cancel()
                        detailsSettleTask = nil
                        detailsSettled = false
                        guard on else { return }
                        refreshDetails()
                        detailsBackdropTask = Task { await followDetailsBackdrop() }
                        // The page's arrival spring (`DeskMotion.arrive`, 0.42 s) lands
                        // first: the readings start their rolls only once it has, never
                        // dancing under the page while it is still coming in.
                        detailsSettleTask = Task { @MainActor in
                            try? await Task.sleep(nanoseconds: 450_000_000)
                            guard !Task.isCancelled else { return }
                            detailsSettled = true
                        }
                    }
            }
            .opacity(showDetails ? 1 : 0)
            .allowsHitTesting(showDetails)
            .accessibilityHidden(!showDetails)
            .animation(reduceMotion ? nil : DeskMotion.arrive, value: showDetails)
        }
        // The Mac's session is a full-screen app: the status bar and the home indicator
        // stand down for its whole life (the boot veil included), and the bottom edge's
        // system swipe defers to the session. Without the deferral the first swipe up
        // from the bottom of the Mac's screen — its Dock, a window's lower edge — sent
        // Henge to the Home Screen at once and paused the Mac; now that swipe brings the
        // home bar back and only the second one leaves. The window's safe insets move
        // with them, which the session's layout reads (`full`, `insets`) and the close
        // waits on (`closeSession` in HengeApp) so the page behind never jumps.
        .statusBarHidden(true)
        .persistentSystemOverlays(.hidden)
        .defersSystemGestures(on: .bottom)
        // The shut-down question is answered where it is asked (stopPrompt, anchored to the
        // pressed button); the force question has no pressed button of its own — it is the
        // wait's verdict — so it stays a dialog at the screen's bottom.
        .confirmationDialog("The Mac did not shut down", isPresented: $confirmForce, titleVisibility: .visible) {
            Button("Force Shut Down", role: .destructive) { forceShutDown() }
            Button("Cancel", role: .cancel) { cancelShutDown() }
        } message: {
            Text("macOS is still running. Force shut down turns it off at once; anything not saved on it is lost.")
        }
        .alert(pauseTitle, isPresented: showingPauseError) {
            Button("OK", role: .cancel) {}
        } message: {
            Text(pauseMessage)
        }
        .onReceive(NotificationCenter.default.publisher(for: QuickActions.pauseRequested)) { _ in
            pauseWanted = true
            Task { await pauseOnceInForeground() }
        }
        .onChange(of: zoomed) { on in
            zoomFollowing?.cancel()
            // The loupe's task is `loupeActive`'s to start and stop (`!zoomed` is part
            // of it): cancelling it here too could kill the one just started when the
            // zoom ends with the keyboard still up.
            zoomFollowing = on ? Task { await followPointer() } : nil
        }
        .onChange(of: loupeActive) { active in
            loupeFollowing?.cancel()
            if !active {
                // The next keyboard opens where its pointer is, not where this one did,
                // and decides again whether the loupe is wanted. Its slide is dropped
                // with the place.
                loupeHome = nil
                loupeWanted = false
                loupePan = .zero
                loupeReturnFrom = nil
            }
            loupeFollowing = active ? Task { await followTypingLoupe() } : nil
            // In and out animated, so the close plays the loupe's own transition while the
            // keyboard slides away under it, instead of the view popping out with the flag.
            withAnimation(reduceMotion ? nil : DeskMotion.panel) { loupeShown = active }
        }
        .onChange(of: display.isExternal) { _, external in
            if external { nativeTouch.stop() }
            // The Mac on an external display keeps its own shape; back on this one it returns
            // to the host's current orientation (if the screen follows this device).
            syncDisplayOrientation(forceExternal: external)
        }
        .onChange(of: nativeTouch.requested) { _, _ in nativeTouch.changedRequest() }
        .onChange(of: pointerNeeded) { needed in
            PointerLock.set(!needed)
            if needed { nativeTouch.stop() }
        }
        .onChange(of: scenePhase) { phase in
            guard phase != .active else {
                display.refresh()
                if !pauseWanted && !pausing { InstantResume.cameBack(mac) } /* Pause Mac: it is saved and closed instead */
                /* iPadOS asks again for the lock only when told to: back from the background, the Mac's pointer followed
                   the iPad's for the rest of a session (25 minutes on 2026-11-29). Ask now and once the window has
                   settled, since it can still be on its way back to full screen. */
                HardwareMouse.shared.refresh()
                PointerLock.set(!pointerNeeded)
                DispatchQueue.main.asyncAfter(deadline: .now() + 1) {
                    guard UIApplication.shared.applicationState == .active else { return }
                    PointerLock.set(!pointerNeeded)
                }
                return
            }
            nativeTouch.stop()
            HardwareKeys.releaseAll()
            HardwareMouse.shared.releaseButtons()
            VolumeClicks.shared.releaseButtons()
            if phase == .inactive && !pausing { InstantResume.pause() }
            if phase == .background && bootRAM > 0 && !pausing && !shuttingDown { InstantResume.suspend(mac, ramMB: bootRAM, cpus: bootCPUs, sound: bootSound) }
        }
        .onChange(of: showDetails) { showing in
            if showing { HardwareKeys.releaseAll(); StickyKeys.shared.releaseAll() }
        }
        .onChange(of: confirmStop) { showing in
            if showing { HardwareKeys.releaseAll(); StickyKeys.shared.releaseAll() }
        }
        // The prompt hangs from the pressed button; when that button leaves the window (the
        // controls hid, or the keyboard came up) the question goes with it, so confirmStop
        // can never sit set under a card that is not there.
        .onChange(of: stopAnchor) { anchor in
            if anchor == nil && confirmStop {
                withAnimation(reduceMotion ? nil : DeskMotion.bounce) { confirmStop = false }
            }
        }
        .onChange(of: typing) { up in
            if up && confirmStop {
                withAnimation(reduceMotion ? nil : DeskMotion.bounce) { confirmStop = false }
            }
        }
        .onPreferenceChange(StopAnchorKey.self) { stopAnchor = $0 }
        .onPreferenceChange(StopPromptHeightKey.self) { if $0 > 0 { stopPromptHeight = $0 } }
        .onAppear {
            UIApplication.shared.isIdleTimerDisabled = true
            HardwareMouse.shared.start()
            VolumeClicks.shared.start()
            savedPassword = GuestPassword.load(for: mac.id)
        }
        .onDisappear {
            UIApplication.shared.isIdleTimerDisabled = false
            QuickActions.clear()
            zoomFollowing?.cancel()
            shutdownTask?.cancel()
            shutdownTask = nil
            StickyKeys.shared.releaseAll()
            HardwareKeys.releaseAll()
            HardwareMouse.shared.stop()
            VolumeClicks.shared.stop()
            MdnsBridge.shared.stop()
        }
        .modifier(ExternalMacDisplayModifier(presentation: MacPresentation(display: display, aspect: displayAspect)))
        .task(id: bootAttempt) { await run() }
        .task(id: bootAttempt) { await watchFrames() }
        .task(id: bootAttempt) { await watchBiometricUnlock() }
        .task { await Sharing.bridge() }
        .task {
            defer { nativeTouch.stop() }
            while !Task.isCancelled {
                nativeTouch.poll(
                    active: state == 1 && scenePhase == .active && !pointerNeeded && !display.isExternal,
                    helperRunning: Sharing.helperRunning)
                try? await Task.sleep(for: .milliseconds(500))
            }
        }
    }

    /// The session's floating notes: the four-finger reveal hint and the wallpaper tip.
    /// One at a time, over the top edge. (A resume that had to start from cold says so on
    /// the starting screen itself, `startingSubtext`, never as a second note over it.)
    @ViewBuilder private func hints(insets: EdgeInsets, width: CGFloat) -> some View {
        if showRevealHint {
            Label("Tap with four fingers to show the controls", systemImage: "hand.tap")
                .font(.system(size: 15, weight: .medium))
                .foregroundStyle(.white)
                .padding(.horizontal, 18).padding(.vertical, 12)
                .deskGlass(in: Capsule())
                .position(x: width / 2, y: insets.top + 40)
                .transition(.opacity)
                .allowsHitTesting(false)
        } else if showWallpaperTip {
            Label("For more speed, give this Mac a still wallpaper.", systemImage: "speedometer")
                .font(.system(size: 15, weight: .medium))
                .foregroundStyle(.white)
                .multilineTextAlignment(.leading)
                .frame(maxWidth: min(width - 40, 520))
                .padding(.horizontal, 18).padding(.vertical, 12)
                .deskGlass(in: RoundedRectangle(cornerRadius: 22, style: .continuous))
                .position(x: width / 2, y: insets.top + 56)
                .transition(.opacity)
                .allowsHitTesting(false)
        }
    }

    /// The Mac as it ended, over everything, when it is no longer running — a crash, a panic
    /// or an unexpected stop. A guest that shut down cleanly never gets here: `run` closes
    /// the session the moment it reaches the stopped state, the way a forced shutdown does,
    /// so there is no "Mac shut down" card to dismiss or restart from.
    @ViewBuilder private func stoppedCard(_ layout: Layout) -> some View {
        // Before the first frame a stop is a boot that couldn't start: the failed-boot
        // screen carries it (Share log, Close) instead of the stopped Mac's card.
        if state == 2 && !pausing && !closing && screenIn {
            StoppedMacView(outcome: henge_vm_exit_outcome(), reason: String(cString: henge_vm_exit_reason()),
                           start: { bootAttempt += 1 }, close: close)
                .frame(width: min(layout.touch.width - 32, 360))
                .position(x: layout.touch.midX, y: layout.fillsPhone ? layout.touch.midY : layout.pad.midY)
                .transition(reduceMotion ? .opacity : .scale(scale: 0.92).combined(with: .opacity))
        }
    }

    // MARK: The boot's veil

    /// The veil's action buttons: one shape for both — a 40-point capsule with its
    /// content centred in it — so the pair matches and the icon and the text both sit
    /// dead centre. (Earlier tries had a fixed label frame over vertical padding, and
    /// then the whole chrome on the pair's HStack, which made the two buttons one
    /// capsule with their contents adrift inside it.)
    ///
    /// The Share log content is an explicit HStack, not a `Label`: a `Label` with a
    /// 15-point semibold font centres its icon and text on the text's baseline, and
    /// `square.and.arrow.up`'s glyph sits high in its own bounds, so the pair rode
    /// above the capsule's centre no matter how the container was framed. Composing
    /// the icon and text by hand with the stack's default centre alignment puts both
    /// on the capsule's centre line.
    private func veilAction<V: View>(_ content: V) -> some View {
        content
            .font(.system(size: 15, weight: .semibold))
            .foregroundStyle(.white)
            .padding(.horizontal, 18)
            .frame(height: 40)
            .background(.white.opacity(0.16), in: Capsule())
    }

    /// Share log's content, by hand for the reason above: the icon and the words on one
    /// centre line, whatever the glyph's own bounds do. The hand-composed stack centres
    /// the glyph's *bounds*, and `square.and.arrow.up`'s ink sits low in them on the
    /// device, so the glyph alone rode ~1 pt under the text's centre — the text was
    /// centred by the stack, the icon was not. The nudge below puts the ink, not the
    /// bounds, on the line the words sit on.
    private var shareLogLabel: some View {
        HStack(spacing: 6) {
            Image(systemName: "square.and.arrow.up")
                .offset(y: -1)
            Text("Share log")
        }
        .accessibilityElement(children: .combine)
    }

    /// The boot's own screen is up: "Mac is starting", or "This Mac couldn't start" when
    /// the boot failed before the first frame. While it is, it stands in place of the
    /// session's other status views — the external display's note, the floating hints,
    /// the stopped Mac's card and the old failed-boot card — so one description at a time
    /// is ever on screen. The pausing card is exclusive in its own right: it takes the
    /// screen while it is up.
    private var bootScreenUp: Bool {
        guard !screenIn, !veilOut, !pausing else { return false }
        if bootFailure != nil { return true }
        if bootFailed || state == 2 || state == 3 { return true }
        return !closing
    }

    /// The starting screen's description, exclusive to how the Mac is starting: from cold
    /// it has none, a start after its save could not be picked up says why, and a start
    /// whose screen is going to an external display says that instead of the external
    /// display's own note.
    private var startingSubtext: String? {
        if let resumeNote { return resumeNote }
        if display.isExternal { return "Its screen will appear on the external display." }
        return nil
    }

    /// The one failed-boot screen: the danger sign over "This Mac couldn't start", the
    /// description for the failure's use case under it, and Share log and Close together
    /// in the veil's stack.
    private func failedVeil(_ subtext: String, screen: CGRect) -> some View {
        StatusOverlay(danger: true,
                      title: "This Mac couldn't start",
                      subtext: subtext,
                      buttons: { AnyView(
                        HStack(spacing: 12) {
                            // The chrome is per button — it sat on the pair's
                            // HStack once, and the two buttons came out as one
                            // capsule with their contents adrift inside it.
                            veilAction(ShareLink(item: HengeLog.logFileURL) {
                                shareLogLabel
                            })
                            // Ends the machine, not just the view: in a wedged
                            // boot the engine still runs the guest — the plain
                            // close left it running with no UI over it, holding
                            // its memory until the app quit. `finish` stops the
                            // engine, throws the resume save away and closes.
                            veilAction(Button("Close") { finish() })
                        }
                      ) },
                      contentFrame: screen)
            .transition(.opacity)
    }

    /// What covers everything while the Mac is not drawing yet: the wheel and "Mac is
    /// starting" while the CPUs work; where the guest died before it ever drew a frame,
    /// or never got under way at all, the danger sign in the wheel's place over "This Mac
    /// couldn't start". Gone with the screen coming up, when the GPU's frames arrive.
    /// The wash is the window's; the content sits on the guest display (`screen`) and
    /// scales with it, so turning the device or moving or shrinking the picture for the
    /// keyboard keeps the lines the size and place the display is at.
    @ViewBuilder private func bootVeil(_ screen: CGRect) -> some View {
        if !screenIn && !veilOut && !pausing {
            if let failure = bootFailure {
                // A boot that failed before the engine ever had a machine: the veil
                // carries it, with the description exclusive to the failure — the room
                // the memory needs, the restart that starts another Mac, or the engine's
                // own reason.
                failedVeil(failure.veilSubtext, screen: screen)
            } else if bootFailed || state == 2 || state == 3 {
                // The guest died or wedged before it ever drew: the veil carries that
                // too, in place of the stopped Mac's card, with the reason left to the
                // log the Share log button opens.
                failedVeil("The guest couldn't boot.\nThe reason is reported in the log.", screen: screen)
            } else if !closing {
                // Smaller and heavier than the other status lines: the title reads as a
                // statement, not a heading. It takes no touches — the Mac beneath is
                // listening even while it boots.
                StatusOverlay(title: "Mac is starting",
                              titleFont: .system(size: 32, weight: .semibold),
                              subtext: startingSubtext,
                              contentFrame: screen)
                    .scaleEffect(reduceMotion || veilIn ? 1 : 0.98)
                    .opacity(reduceMotion || veilIn ? 1 : 0)
                    .transition(.opacity)
                    .allowsHitTesting(false)
            }
        }
    }

    /// Watches for the GPU's first frames: a few land, then the veil fades out first and
    /// the screen fades in behind it, so the two never blur through each other. It is also
    /// the boot's judge: the engine can report a Mac running while the guest is wedged in
    /// its own panic trap — CPUs halting as they panic, one of three still not halted, and
    /// never reaching the stopped state the danger branch waits on, so "Mac is starting"
    /// would spin over a dead guest for ever. Fewer CPUs on than the boot was given, held
    /// for fifteen seconds with no frame drawn, is a failed boot, whatever the engine calls
    /// it. The seconds are the decision's grace: secondary CPUs come on one by one in a
    /// healthy boot, and a shortfall that brief is start-up, not a panic — judging it at
    /// three seconds killed boots that were still on their way up. Five was not enough
    /// either: a warm boot's iBoot ran past five seconds on the boot CPU alone (2026-12-27,
    /// build a314926d) and logged "the guest isn't starting" before starting fine.
    private func watchFrames() async {
        screenIn = false
        veilOut = false
        veilIn = false
        bootFailed = false
        let baseline = henge_vm_gpu_frames()
        var shortSince: Date?
        // The veil arrives after the first frame of the session is on screen, the way the
        // Home page arrives: in the same transaction the 0 to 1 would simply be there.
        try? await Task.sleep(nanoseconds: 80_000_000)
        guard !Task.isCancelled else { return }
        if reduceMotion {
            veilIn = true
        } else {
            withAnimation(DeskMotion.appear) { veilIn = true }
        }
        while !Task.isCancelled && henge_vm_gpu_frames() == baseline {
            let expected = bootCPUs > 0 ? bootCPUs : cpus
            let on = henge_vm_cpus_on()
            if expected > 0 && on < expected {
                if shortSince == nil { shortSince = Date() }
                if !bootFailed, let shortSince, Date().timeIntervalSince(shortSince) > 15 {
                    bootFailed = true
                    HengeLog.log("session", "only \(on) of \(expected) CPUs on for 15 s with no frame drawn (state \(henge_vm_state())): the guest isn't starting")
                    henge_vm_note_stall()
                }
            } else {
                shortSince = nil
            }
            try? await Task.sleep(nanoseconds: 250_000_000)
        }
        guard !Task.isCancelled else { return }
        bootFailed = false
        try? await Task.sleep(nanoseconds: 150_000_000)
        guard !Task.isCancelled else { return }
        if reduceMotion {
            veilOut = true
            screenIn = true
            showRevealHintIfDue()
            return
        }
        // Out first, then in: the Mac's screen fades from black under a veil that is
        // already gone, with no moment where both are half there.
        withAnimation(.easeInOut(duration: 0.22)) { veilOut = true }
        try? await Task.sleep(nanoseconds: 220_000_000)
        guard !Task.isCancelled else { return }
        withAnimation(.easeInOut(duration: 0.5)) { screenIn = true }
        showRevealHintIfDue()
    }

    /// The first starts' four-finger hint waits for the boot's screen to leave and then
    /// shows for its four seconds: drawn during the boot, it sat over "Mac is starting"
    /// and was gone before the Mac's own screen ever arrived.
    private func showRevealHintIfDue() {
        guard revealHintAfterBoot else { return }
        revealHintAfterBoot = false
        withAnimation(reduceMotion ? nil : DeskMotion.panel) { showRevealHint = true }
        DispatchQueue.main.asyncAfter(deadline: .now() + 4) { showRevealHint = false }
    }

    /// The Mac's login screen, told by the login window's own password process: the guest's
    /// `SecurityAgent` (Authorization Services' login-window agent) holds the password
    /// field. The engine latches it once per boot (henge_vm_login_screen_seen, machine.c):
    /// a process sample that names it, or the walk of the guest's process list that finds
    /// it while it sleeps (proc_scan.c) — a sample alone caught it only when a key press
    /// woke it, after the user had begun typing. The latch is there over the boot's Apple
    /// logo (the agent starts with the window, before it shows), so the ask waits for the
    /// login window's own picture: the boot screen is black with the logo, and the login
    /// window fills the screen (`MacPreview.litShare`). Its console's lock state is kept
    /// as a second sign for kernels that print it (henge_vm_lock_events, vmapple.c) — the
    /// kernels from macOS 15 on do not. The Unlock setting stores the password in this
    /// device's Keychain (GuestPassword); a sign asks for Face ID or Touch ID and, once it
    /// passes, types the password into the password box the login screen keeps the focus
    /// in, and presses Return. Both are per boot, so a fresh boot asks again. The Face ID
    /// prompt is a system sheet — Henge goes inactive under it and the session pauses the
    /// Mac (InstantResume), so the typing waits for the Mac to run on as the sheet
    /// closes. Without the setting, nothing watches for anything.
    @State private var lockEventsSeen: UInt32 = 0
    /// The login-screen latch has already asked this boot: a later sample or walk must
    /// not ask a second time.
    @State private var loginScreenAsked = false
    /// Whether the Mac is at its login screen now. The Face ID latch only says the
    /// login screen has been seen since boot, not that it is still there, so the loupe's
    /// bottom-centre look cannot key off it forever. This clears when the engine's own
    /// walk finds no SecurityAgent any more — three process-list walks in a row, the Mac
    /// has finished logging in — not when the password has merely been typed; a console
    /// lock event arms it again, and the engine's gone latch clears with it.
    @State private var atLoginScreen = false
    @State private var loginCleared = false
    /// Whether macOS has finished logging in: the Touch Bar's waiting message (and the
    /// Touch Bar itself) is only shown from then on, so it does not sit over the boot or
    /// login screen. Set by the engine's login-gone signal — three process-list walks in
    /// a row without SecurityAgent, after the password has been accepted and the login
    /// window closes — by a resumed Mac that shows no login screen, or by the
    /// desktop-time fallback for a Mac that logs in by itself.
    @State private var pastLoginScreen = false
    /// This session picked the Mac up from a save: its picture is already on screen
    /// (no paint to wait for), and its login screen, if it was at one, is the same one.
    @State private var macResumed = false
    /// The Mac's saved password (GuestPassword), read once as the session stands up: the
    /// overlay's Face ID button is shown while there is one to type.
    @State private var savedPassword: String?
    /// The overlay's Face ID button has an ask under way: a second tap while the sheet is
    /// up must not stack another prompt and another password.
    @State private var unlockRunning = false
    /// This device's biometry kind, read once: the overlay's unlock button wears the face
    /// or the fingerprint to match, and names the one the device has.
    private static let biometry: LABiometryType = {
        let context = LAContext()
        var error: NSError?
        _ = context.canEvaluatePolicy(.deviceOwnerAuthenticationWithBiometrics, error: &error)
        return context.biometryType
    }()
    private var biometrySymbol: String { Self.biometry == .touchID ? "touchid" : "faceid" }
    private var biometryName: String { Self.biometry == .touchID ? "Touch ID" : "Face ID" }

    private var loginLoupe: Bool { !pastLoginScreen || atLoginScreen }

    private func watchBiometricUnlock() async {
        lockEventsSeen = 0
        loginScreenAsked = false
        atLoginScreen = false
        loginCleared = false
        pastLoginScreen = false
        var lockEvents: UInt32 = 0
        var watchTicks = 0
        while !Task.isCancelled {
            watchTicks += 1
            let events = henge_vm_lock_events()
            let login = henge_vm_login_screen_seen() == 1
            var relocked = false
            if events > lockEvents {
                lockEvents = events
                relocked = true
                // The screen may be locked again: the engine's gone latch clears, so its
                // walk looks for SecurityAgent at the re-locked screen, and the loupe
                // watches its password box until the next unlock.
                henge_vm_login_reset()
                loginCleared = false
                atLoginScreen = true
            }
            if login, !loginCleared, !atLoginScreen {
                atLoginScreen = true
            }
            // The Mac is logged in: three of the engine's walks entered the process list
            // and found no SecurityAgent. Not the tick of a re-lock — that reset is the
            // walk's own order to look again.
            if atLoginScreen, !loginCleared, !relocked, henge_vm_login_screen_gone() == 1 {
                loginCleared = true
                atLoginScreen = false
            }
            if loginCleared, !relocked {
                pastLoginScreen = true
            }
            // A resumed Mac is already past its boot: no login screen appears and the
            // latch stays clear at the desktop. Once the engine's walks have had their
            // moment to find SecurityAgent (if the save was taken at a login screen), the
            // Mac is past it.
            if macResumed, !pastLoginScreen, watchTicks >= 4, !login, !atLoginScreen {
                pastLoginScreen = true
            }
            // Either sign is the one login screen: both are marked together, so the console
            // event and the latch never ask twice for the same screen. A later lock's own
            // console event still counts again after that.
            if events > lockEventsSeen || (login && !loginScreenAsked) {
                lockEventsSeen = events
                loginScreenAsked = true
                await biometricUnlock()
            }
            try? await Task.sleep(for: .milliseconds(500))
        }
    }

    private func biometricUnlock() async {
        guard UserDefaults.standard.bool(forKey: "henge.biometricUnlock"),
              let password = GuestPassword.load(for: mac.id), !password.isEmpty,
              !closing else { return }
        // The latch can be set before the Mac's first frame is on screen, or while Henge
        // is away: wait for the session to be visible and active instead of dropping it.
        while !Task.isCancelled, !closing, state == 1, !(screenIn && scenePhase == .active) {
            try? await Task.sleep(for: .milliseconds(500))
        }
        guard !Task.isCancelled, state == 1, screenIn, !closing, scenePhase == .active else { return }
        // The latch (SecurityAgent) is there while the Mac draws its boot screen — the
        // Apple logo and the progress bar over black — so that alone asked too early.
        // The login window fills the screen with its own picture, so that is what the ask
        // waits for: the screen's lit share rises from the boot screen's few bright pixels
        // to the wallpaper's (`MacPreview.litShare`). The boot screen's share is kept from
        // the wait's first sample (capped at 0.04, so a window already up when the wait
        // starts cannot raise it out of reach), and the ask goes once the share rises 0.02
        // above it — 0.03 at least — as the picture begins to appear, where the fixed
        // 0.12 passed only once the wallpaper had filled enough of the screen, a few
        // seconds behind the window. Bounded at 120 s so a guest whose screen this app
        // cannot read still asks. A resumed Mac's screen is already past its boot: its
        // picture needs no waiting for.
        if !macResumed {
            let height = max(1, Int(CGFloat(64) / displayAspect))
            var floor: Double?
            var waited = 0.0
            while !Task.isCancelled, !closing, state == 1, waited < 120 {
                let share = await Task.detached(priority: .userInitiated) {
                    MacPreview.litShare(width: 64, height: height)
                }.value
                if let share {
                    let base = floor ?? min(share, 0.04)
                    floor = base
                    if share > max(0.03, base + 0.02) { break }
                }
                try? await Task.sleep(for: .milliseconds(250))
                waited += 0.25
            }
        }
        guard !Task.isCancelled, state == 1, screenIn, !closing, scenePhase == .active else { return }
        let context = LAContext()
        var error: NSError?
        guard context.canEvaluatePolicy(.deviceOwnerAuthenticationWithBiometrics, error: &error) else {
            HengeLog.log("input", "biometric unlock: biometrics are not available: \(error?.localizedDescription ?? "no reason given")")
            return
        }
        HengeLog.log("input", "biometric unlock: \(mac.name) reached its login screen")
        do {
            let ok = try await context.evaluatePolicy(.deviceOwnerAuthenticationWithBiometrics,
                                                      localizedReason: "Unlock \(mac.name)")
            guard ok, !Task.isCancelled, !closing else { return }
            HengeLog.log("input", "biometric unlock: typing the password into the login screen")
            await typePasswordAfterSheet(password)
            // The password is in and Return goes to the login window. The Touch Bar and
            // the loupe stay as they are until the engine's own walks report the login
            // screen gone — macOS finished logging in — not merely because the password
            // was typed; a rejected password leaves the login screen up, and the next
            // unlock's typing is watched by the same walk.
            HengeLog.log("input", "biometric unlock: password and Return sent; waiting for the Mac to finish logging in")
        } catch {
            HengeLog.log("input", "biometric unlock: \(error.localizedDescription)")
        }
    }

    /// The overlay's Face ID button: asks for Face ID or Touch ID and, once it passes,
    /// types the Mac's saved password and Return at whatever prompt the Mac is showing —
    /// the login screen, a lock screen, or a password sheet in an app. The automatic
    /// unlock watches the login screen only, so a prompt on the desktop (or a re-lock the
    /// console never printed) is answered from here, with the same precise typing.
    private func typePasswordWithBiometrics() {
        guard !closing, !unlockRunning,
              let password = GuestPassword.load(for: mac.id), !password.isEmpty else {
            HengeLog.log("input", "biometric unlock: no password saved for \(mac.name)")
            return
        }
        unlockRunning = true
        Task { @MainActor in
            defer { unlockRunning = false }
            let context = LAContext()
            var error: NSError?
            guard context.canEvaluatePolicy(.deviceOwnerAuthenticationWithBiometrics, error: &error) else {
                HengeLog.log("input", "biometric unlock: biometrics are not available: \(error?.localizedDescription ?? "no reason given")")
                return
            }
            do {
                let ok = try await context.evaluatePolicy(.deviceOwnerAuthenticationWithBiometrics,
                                                          localizedReason: "Type \(mac.name)'s password")
                guard ok, !Task.isCancelled, !closing else { return }
                HengeLog.log("input", "biometric unlock: typing the password for the overlay button")
                await typePasswordAfterSheet(password)
                HengeLog.log("input", "biometric unlock: password and Return sent from the overlay button")
            } catch {
                HengeLog.log("input", "biometric unlock: \(error.localizedDescription)")
            }
        }
    }

    /// After Face ID or Touch ID passes: the system sheet makes Henge inactive and the
    /// session pauses the Mac (`InstantResume.pause`), then runs it on as the sheet closes
    /// (`cameBack`, queued behind the pause on InstantResume's own queue). The session's
    /// `state` is a poll behind: wait on the engine's own state, and let the Mac settle
    /// before typing — `henge_vm_key` drops every key while the engine is paused, so
    /// typing a moment too soon lost the whole password. At the login screen the window's
    /// picture can still be filling in after a resume, and keys sent into the window as it
    /// appeared could lose the first of them: wait there for the picture to settle before
    /// the settle every typing takes.
    private func typePasswordAfterSheet(_ password: String) async {
        var back = 0.0
        while !Task.isCancelled, !closing, back < 10,
              scenePhase != .active || henge_vm_state() != 1 {
            try? await Task.sleep(for: .milliseconds(100))
            back += 0.1
        }
        guard !Task.isCancelled, henge_vm_state() == 1, !closing else { return }
        await settleLoginPicture()
        guard !Task.isCancelled, henge_vm_state() == 1, !closing else { return }
        await Keys.typePrecisely(password)
        await Keys.typePrecisely("\n")
    }

    /// At the login screen, wait until the Mac's picture stops filling in (three 100 ms
    /// lit-share samples alike) before keys go in, bounded so a screen this app cannot
    /// read still types; elsewhere — a lock screen or a password sheet in an app — only
    /// the typing's settle applies.
    private func settleLoginPicture() async {
        let settle = 0.65
        if pastLoginScreen {
            try? await Task.sleep(for: .milliseconds(Int(settle * 1000)))
            return
        }
        let height = max(1, Int(CGFloat(64) / displayAspect))
        let started = Date()
        var previous: Double?
        var still = 0
        while !Task.isCancelled, !closing, henge_vm_state() == 1 {
            let elapsed = Date().timeIntervalSince(started)
            if elapsed >= 2.5 { break }
            let share = await Task.detached(priority: .userInitiated) {
                MacPreview.litShare(width: 64, height: height)
            }.value
            if let share {
                still = previous.map { abs(share - $0) < 0.003 ? still + 1 : 0 } ?? 0
                previous = share
            }
            if elapsed >= settle, still >= 2 { break }
            try? await Task.sleep(for: .milliseconds(100))
        }
        let remaining = settle - Date().timeIntervalSince(started)
        if remaining > 0 { try? await Task.sleep(for: .milliseconds(Int(remaining * 1000))) }
    }

    /// When there is something of the app's to point at, iPadOS gets its own pointer back.
    /// A wedged boot counts: with the pointer still locked to the Mac — which the engine
    /// insists is running — every click on the veil's buttons went into the guest and the
    /// buttons did nothing. Finishing a shutdown counts too, the transient before the stop.
    private var pointerNeeded: Bool { state == 2 || state == 3 || bootFailed || showDetails || confirmStop || bootFailure != nil || pausing || pauseError != nil || shuttingDown || confirmForce }

    /// The typing loupe is up: the keyboard is up, the screen is not already zoomed in
    /// (there the whole screen is big, and a loupe would say nothing new), the Mac is
    /// running and its screen is the one on this device. The view adds the landscape
    /// check from the current layout, so a rotation never leaves an old orientation
    /// behind: in portrait the picture already fills the width and a loupe says nothing new.
    private var loupeActive: Bool { typing && !zoomed && state == 1 && !display.isExternal }

    /// The zoom tools are the Magic Trackpad 2's. A Mac keeps the pointer it started with, so
    /// `zoomMode` — the engine's mode read while the Mac runs, once — is what this session's
    /// Mac is using: not the setting, which applies the next time a Mac starts, and not a read
    /// as the Mac closes, when the engine falls back to the default.
    private var zoomAvailable: Bool { zoomMode ?? (henge_vm_pointer_mode() == HV_POINTER_TRACKPAD) }

    /// The session's chrome flags as one tag, so the panels' shared spring has one value to watch.
    /// (The body's modifier chain is at the edge of what the type checker solves; one trigger keeps it under.)
    private var chromeMotion: Int {
        var tag = 0
        if zoomed { tag |= 1 << 0 }
        if typing { tag |= 1 << 1 }
        if controlsHidden { tag |= 1 << 2 }
        if showRevealHint { tag |= 1 << 3 }
        if showWallpaperTip { tag |= 1 << 4 }
        if resumeNote != nil { tag |= 1 << 5 }
        if pausing { tag |= 1 << 6 }
        if bootFailure != nil { tag |= 1 << 8 }
        if shuttingDown { tag |= 1 << 9 }
        if confirmForce { tag |= 1 << 10 }
        // A stopped Mac is not part of this: the card's spring is its own (`stoppedCard`),
        // so the stop does not move the screen's frame or the veil with it.
        return tag
    }

    // MARK: Display shape

    /// The Mac screen turns with the host when its shape follows this device (Settings ›
    /// Screen › Shape: This device): the guest swaps its display's width and height so a
    /// portrait host draws a portrait desktop instead of a letterboxed landscape one. A
    /// fixed 16:9 screen, or a screen sent to an external display, keeps its own orientation.
    private var displaySwapped: Bool {
        mac.followsDeviceShape && !display.isExternal && !hostLandscape
    }

    /// The Mac display's shape in this session: the pixel aspect the layout fits and the
    /// loupe and previews read. Swapped with the guest's mode when the host has turned.
    private var displayAspect: CGFloat {
        displaySwapped ? 1 / mac.aspect : mac.aspect
    }

    /// The guest display's pixel grid as it is oriented now: the pointer is reported in it.
    private var displayPixels: (width: Int, height: Int) {
        let s = mac.screen
        return displaySwapped ? (width: s.height, height: s.width) : (width: s.width, height: s.height)
    }

    /// Tells the guest display the host's orientation, when the Mac is running or paused (the
    /// engine's own state; the session's polled `state` can be behind). Before a start,
    /// `run()` puts the orientation into the engine itself. `forceExternal` carries the
    /// display router's new external answer in the change that just announced it.
    private func syncDisplayOrientation(forceExternal: Bool? = nil) {
        let s = henge_vm_state()
        guard s == 1 || s == 4 else { return }
        let external = forceExternal ?? display.isExternal
        let swapped = mac.followsDeviceShape && !external && !hostLandscape
        henge_vm_set_display_swap(swapped ? 1 : 0)
    }

    /// The host window changed shape. External displays are left out: the Mac on an external
    /// display keeps its own shape and is not turned by the host's rotations.
    private func setHostLandscape(_ isLandscape: Bool) {
        hostLandscape = isLandscape
        guard mac.followsDeviceShape, !display.isExternal else { return }
        syncDisplayOrientation()
    }

    // MARK: Layout

    /// Where everything goes, in points from the device's top left corner.
    private struct Layout {
        let screen: CGRect
        let touch: CGRect     // what is a trackpad besides the pad itself
        let fillsPhone: Bool
        let corner: CGFloat
        let toolsY: CGFloat
        let pad: CGRect
        let insets: EdgeInsets
        var barY: CGFloat?    // where the controls go in the space beside the screen, if it has room for them
        /// The display flush with the device's own edges on every side: there the faint
        /// rim that marks its edge would only draw a line inside the device's edge, and
        /// stands down. A display pulled in from an edge (the upright window, the typing
        /// step-back, an iPad's insets) keeps it.
        let fullBleed: Bool

        var shown: CGSize {
            CGSize(width: min(touch.width / max(screen.width, 1), 1), height: min(touch.height / max(screen.height, 1), 1))
        }

        init(full: CGSize, insets: EdgeInsets, landscape: Bool, zoomed: Bool, typing: Bool, centre: CGPoint, aspect: CGFloat) {
            self.insets = insets
            let big = full.height >= 600 // an iPad on its side, or a window on one
            // The picture's corner. Edge to edge the picture takes the device screen's own
            // shape — the device's round corners exactly, as the display is the screen.
            // Pulled in from that edge — the typing step-back — the corner comes back and
            // stays concentric with the device border: the device's own corner
            // (`Device.screenCornerRadius`) less the pull-in beyond the strip the picture
            // must stay out of, at least that pull-in itself, so it scales down with the
            // shrinking picture instead of staying one flat cut, and a keyboard opening
            // starts the animation from the device's corners rather than a square display.
            // The upright window scales it by the picture's own height instead (see the
            // upright branch below).
            let hostCorner: CGFloat = Device.screenCornerRadius
            func concentric(_ pullIn: CGFloat, buffer: CGFloat) -> CGFloat {
                let beyond = pullIn - buffer
                if beyond <= 0 { return hostCorner }
                return max(hostCorner - beyond, beyond)
            }
            if zoomed {
                // Upright, as tall as the device. On its side, bigger than it fits: a big screen needs less.
                let height = landscape ? full.height * (big ? 1.5 : 2) : max(full.height - insets.bottom, full.width / aspect)
                let width = height * aspect
                let x = min(0, max(full.width - width, full.width / 2 - centre.x * width))
                let y = min(0, max(full.height - height, full.height / 2 - centre.y * height))
                screen = CGRect(x: x, y: y, width: width, height: height)
                touch = CGRect(origin: .zero, size: full)
                fillsPhone = true
                corner = hostCorner
                toolsY = 0
                pad = .zero
            } else if landscape, big {
                // An iPad keeps clear of its side insets; a big iPhone (iPhone Duo) fills edge to edge.
                let side = Device.isPad ? 2 * max(insets.leading, insets.trailing) : 0
                let rest = max(min(full.height, (full.width - side) / aspect), 200)
                // While the keyboard is up the Mac keeps its size: it steps back to 0.95 of
                // it and stays under the controls, and the keyboard lies over its lower
                // part. Fitting the picture above the keyboard shrank the whole Mac to a
                // stamp, and the guest was unreadable for as long as typing lasted.
                let height = typing ? rest * 0.95 : rest
                let width = height * aspect
                // The picture stays centred while typing: the keyboard and the controls
                // layer over it instead of pushing it into a row below them.
                let y = (full.height - height) / 2
                screen = CGRect(x: (full.width - width) / 2, y: y, width: width, height: height)
                touch = CGRect(origin: .zero, size: full)
                fillsPhone = true
                corner = typing ? concentric((rest - height) / 2, buffer: 0) : hostCorner
                toolsY = 0
                pad = .zero
                if y - insets.top >= 54 { barY = insets.top + (y - insets.top) / 2 }
            } else if landscape {
                // Edge to edge. Phones wider than the Mac fill the height with room to spare beside the
                // Dynamic Island; a squarer phone (iPhone Duo) fills all of it, island and corners included.
                let height = min(full.height, full.width / aspect)
                let width = height * aspect
                screen = CGRect(x: (full.width - width) / 2, y: (full.height - height) / 2, width: width, height: height)
                touch = CGRect(origin: .zero, size: full)
                fillsPhone = true
                corner = hostCorner
                toolsY = 0
                pad = .zero
            } else if aspect < 1 {
                // The Mac's display has turned with the host and now has this device's
                // shape: it fills the upright window as it does on its side, with the
                // controls floating over it, instead of leaving room for a tool row the
                // portrait display would not fit beside.
                let height = min(full.height, full.width / aspect)
                let width = height * aspect
                screen = CGRect(x: (full.width - width) / 2, y: (full.height - height) / 2, width: width, height: height)
                touch = CGRect(origin: .zero, size: full)
                fillsPhone = true
                corner = hostCorner
                toolsY = 0
                pad = .zero
            } else {
                // Upright, a landscape-shaped Mac sits above the tool row with the pad below it.
                let width = full.width - 16
                let height = width / aspect
                // Upright, the screen sits in the middle of the window — and stays there
                // unless the keyboard and the bar above it would cover it: only then does
                // it move up, to 8 points below the top safe edge, the same distance its
                // sides keep. Moving it whenever the keyboard showed moved it off centre
                // even when nothing covered it.
                let rest = (full.height - height) / 2
                let covered = typing && rest + height > full.height - insets.bottom
                let y = covered ? insets.top + 8 : rest
                screen = CGRect(x: (full.width - width) / 2, y: y, width: width, height: height)
                touch = screen
                fillsPhone = false
                // Upright the display floats inside the window, smaller than the device's
                // screen: the device's own radius at full size read over-rounded on the
                // smaller picture beside the landscape display, whose corners are the
                // screen's own. The radius keeps the device's proportion instead — the
                // screen's corner over the device's short side, at the picture's own
                // height, so upright and landscape wear the same corners at their size.
                corner = hostCorner * min(1, height / max(min(full.width, full.height), 1))
                toolsY = screen.maxY + 10
                let top = typing ? screen.maxY + 8 : toolsY + 54 + 10
                let bottom = full.height - insets.bottom - (typing ? 8 : 0)
                pad = CGRect(x: 8, y: top, width: width, height: max(bottom - top, 60))
            }
            // A half point of slack: the arithmetic above is exact, and only a real
            // pull-in from an edge should leave the rim showing.
            fullBleed = screen.minX <= 0.5 && screen.minY <= 0.5
                && screen.maxX >= full.width - 0.5 && screen.maxY >= full.height - 0.5
        }
    }

    // MARK: Upright

    @ViewBuilder private func uprightControls(_ layout: Layout) -> some View {
        // A plate the window's size, under the row: the mask at the end has to stay
        // where the screen is while the row travels, and a mask hung on the row itself
        // rode with its own offset — the cut-out moved up with the row, so nothing was
        // ever hidden and the row slid in from above the window. The plate holds the
        // cut-out still, and takes no touches of its own: the row on it takes theirs.
        Color.clear
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .allowsHitTesting(false)
            .overlay(alignment: .topLeading) {
                // The wrapper is what the row's transaction hangs on: it survives the
                // row's removal, so the hide keeps its own curve instead of the one the
                // session's shared spring hands down — the two fire on the same flag,
                // and between them the hide arrived with no animation at all.
                Group {
                    if !controlsHidden {
                        // Paste is the system's PasteButton, which hides itself when
                        // there is nothing pasteable to offer. Checked here, on the
                        // main actor: `UIPasteboard.general.hasStrings` is the same
                        // question PasteButton answers about a String payload.
                        let pasteAvailable = UIPasteboard.general.hasStrings
                        // The spacing is the floating pill's own — with its divider — only a
                        // little wider: a spaced group under the Mac, not a tight strip.
                        HStack(spacing: savedPassword != nil ? 4 : 12) {
                            tool("eye.slash", "Hide controls") { hideControls() }
                            tool("keyboard", "Keyboard") { typingFromFocus = false; typing = true }
                            // Face ID and the saved password, for any prompt the Mac puts
                            // up (a lock screen, a password sheet): the automatic unlock
                            // only watches the login screen itself.
                            if savedPassword != nil {
                                tool(biometrySymbol, "Type password with \(biometryName)") { typePasswordWithBiometrics() }
                            }
                            if pasteAvailable { pasteTool }
                            if zoomAvailable {
                                tool("plus.magnifyingglass", "Zoom in") { zoomed = true }
                            }
                            tool("info.circle", "Details") { openDetails() }
                            Rectangle().fill(Desk.hairline).frame(width: 1, height: 22).padding(.horizontal, 4)
                            tool("power", "Shut down", tint: Desk.bad) { stopTapped() }
                                // Where the pressed button is, for the prompt to hang from.
                                .background(GeometryReader { g in
                                    Color.clear.preference(key: StopAnchorKey.self, value: g.frame(in: .global))
                                })
                        }
                        .padding(.horizontal, savedPassword != nil ? 6 : 22)
                        // A little narrower than the pad: the tools stand together as one
                        // group under the Mac.
                        .frame(width: layout.pad.width - 26, height: 54)
                        // No capsule behind the row: upright, the tools sit on the
                        // page itself.
                        // Up behind the display while the keyboard is up: the same 84 points
                        // that put the whole row inside the display's rect, where the plate's
                        // cut-out hides it — the hide four fingers give the row, while the
                        // keyboard is up. Mounted while typing rather than taken out: a
                        // removal kept the row at its old place, below a display that had
                        // already moved up, so it slid nowhere near behind it and simply
                        // vanished.
                        .offset(y: typing ? -84 : 0)
                        // Out from *behind* the display, in both directions — below
                        // in depth, not just below on screen. The `.toolsRise`
                        // transition (Theme) rides the row's own bounds, and starts it
                        // wholly behind the screen — 84 points above its rest puts all
                        // of it inside the display's rect, where the plate's cut-out
                        // hides it — and slides it down out from behind the screen's
                        // bottom edge on a late-biased curve: the slide keeps its
                        // speed throughout, but the scale-up is held back to the
                        // second half, so at the midpoint the row is still near its
                        // starting size and only grows to full size as it lands — a
                        // slide first, a scale-up second, instead of both in lockstep.
                        // Until it clears the edge it is hidden by the *cut-out*, not
                        // merely faded. Hiding is the same transition played backwards
                        // (removing a view runs its insertion transition in reverse):
                        // it sinks back up behind the screen and shrinks into the edge
                        // it came from. Reduce Motion just fades.
                        .transition(reduceMotion ? .opacity : .toolsRise)
                    }
                }
                .padding(.leading, layout.pad.minX + 13)
                .padding(.top, layout.toolsY)
                .transaction { transaction in
                    // The row's own curve, for its own coming and going: the
                    // session's shared spring fires on the same flag (it drives the
                    // floating pill too), and between the two the hide arrived with
                    // no animation at all.
                    transaction.animation = reduceMotion ? nil : DeskMotion.toolsRise
                }
            }
            // The screen's own rounded rect cut out of the plate — even-odd fill of
            // the window with the screen inside it — so the part of the row over the
            // screen, which is its whole travelling height on the way out or the way
            // back, is invisible. What is left appears at the screen's bottom edge
            // exactly as if the display still covered it. Hung on the plate, outside
            // the transition, so it stays on the screen while the row moves through
            // it.
            .mask {
                ScreenHoleMask(screen: layout.screen, corner: layout.corner)
                    .fill(Color.white, style: FillStyle(eoFill: true))
            }
    }

    /// The window with the screen's rounded rect cut out of it — even-odd fill of the
    /// two, so the inner one is a hole. The portrait tool row's mask: the row sits above
    /// the boot veil now (its wash read the tools grey under the display's old z-order),
    /// so the emerge-from-behind illusion is this shape's, not the display's z-order.
    /// It hangs on the window-sized plate the row travels over, never on the row itself:
    /// on the row it rode with the row's own offset and cut nothing away
    /// (`uprightControls`). The screen rect is in the window's own space (`Layout` works
    /// in `full`, and the session's stack is the full window over the safe areas), the
    /// same space the plate is laid out in.
    private struct ScreenHoleMask: Shape {
        var screen: CGRect
        var corner: CGFloat

        func path(in rect: CGRect) -> Path {
            var path = Path()
            path.addRect(rect)
            path.addPath(Path(roundedRect: screen, cornerRadius: corner, style: .continuous))
            return path
        }
    }

    private func hint(_ strong: String, _ rest: String) -> some View {
        (Text(strong).foregroundColor(Desk.dim).fontWeight(.semibold) + Text(" \(rest)").foregroundColor(Desk.faint))
            .font(.system(size: 15))
    }

    /// The paste tool: the disc and the glyph are the app's own — the highlight is
    /// `Desk.pasteHighlight` at its 15 %, nothing over it and nothing under it — and the
    /// system `PasteButton` sits over them invisible, carrying only the tap. It has to be
    /// the system's button that acts: iOS asks no permission for its own paste button, as
    /// it would if the app read the clipboard itself. Every styling of the system button
    /// (`tint`, an overlay over its chrome) lost: it paints its own fill whatever the tint
    /// says, and anything layered on that read as a light grey, not the 15 % the design
    /// keeps. Fully transparent views still take touches, so the hidden button answers.
    private var pasteTool: some View {
        ZStack {
            Circle()
                .fill(Desk.pasteHighlight)
            Image(systemName: "doc.on.clipboard")
                .font(.system(size: 14, weight: .medium))
                .foregroundStyle(.white)
            PasteButton(payloadType: String.self) { texts in
                if let text = texts.first { Sharing.paste(text) }
            }
            .labelStyle(.iconOnly)
            .buttonBorderShape(.circle)
            .opacity(0)
        }
        // The size the other tools stand at: a 30-point disc centred in the 44-point slot.
        .frame(width: 30, height: 30)
        .frame(width: 44, height: 44)
        .contentShape(Rectangle())
    }

    /// Hides the session's controls; four fingers on the screen bring them back. The first
    /// few times say so. The row takes its own rise both ways (see `uprightControls`);
    /// everything else the flag moves keeps the panel spring through `chromeMotion`.
    private func hideControls() {
        // The row's own curve at the source, like the reveals above: the hide's removal
        // transition takes its animation from this transaction, and the shared chrome
        // keeps the panel spring through the stack-wide `.animation` on `chromeMotion`.
        withAnimation(reduceMotion ? nil : DeskMotion.toolsRise) {
            controlsHidden = true
            typing = false
            // The question hangs from the pressed button; hiding the rows takes it away
            // with them, so it is answered as gone rather than left set with no anchor.
            // Its own bounce reversed, as every way out of it is.
            withAnimation(reduceMotion ? nil : DeskMotion.bounce) { confirmStop = false }
        }
        guard revealHintsShown < 3 else { return }
        revealHintsShown += 1
        withAnimation(reduceMotion ? nil : DeskMotion.panel) { showRevealHint = true }
        DispatchQueue.main.asyncAfter(deadline: .now() + 3) {
            withAnimation(reduceMotion ? nil : DeskMotion.panel) { showRevealHint = false }
        }
    }

    private func tool(_ symbol: String, _ label: String, tint: Color = Desk.text, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Image(systemName: symbol)
                .font(.system(size: 19, weight: .medium))
                .foregroundStyle(tint)
                .frame(width: 44, height: 44)
                .contentShape(Rectangle())
        }
        .buttonStyle(DeskToolButtonStyle())
        .accessibilityLabel(label)
    }

    /// The Touch Bar's shelf for a window. Its popup's bottom edge stands a clearance above
    /// the window's bottom: the keyboard plus `gap` while typing, a `side` margin in the
    /// landscape overlay (the Mac's picture runs behind it to the edge there), and upright
    /// above the Mac's display — the tool row and the trackpad sit below the screen, so the
    /// shelf stands over its top edge and overlaps neither. Its own rise, from the bottom
    /// edge it stands at, carries the bar itself (the popup's own travel, `touchBarRise`) on
    /// the controls' bring-up curve, so the touchbar slides up with the row instead of
    /// riding a full-window container the move transition shifted offscreen.
    private func touchBarShelf(full: CGSize, screen: CGRect, landscape: Bool, fills: Bool, insets: EdgeInsets) -> some View {
        let strip = touchBar.strip ?? touchBar.lastStrip
        let height = TouchBarShelf.height(full: full, strip: strip)
        let bottom: CGFloat
        if typing {
            bottom = insets.bottom + TouchBarShelf.gap
        } else if landscape {
            bottom = TouchBarShelf.side
        } else if zoomed {
            // Magnified upright the display fills the window, so there is no room above
            // it: the shelf stands over the floating pill at the window's bottom instead
            // (the pill's 50 points, 9 from the safe bottom, and the 8-point gap).
            bottom = insets.bottom + 67
        } else if fills {
            // A portrait-shaped display turned with the host also fills the upright
            // window: the shelf floats over its lower edge as it does on its side.
            bottom = TouchBarShelf.side
        } else {
            bottom = full.height - screen.minY + 10
        }
        // No fade under the rise: the bar slides in and out as one piece with its
        // popup, and only Reduce Motion falls back to a plain fade.
        let rise: AnyTransition = reduceMotion
            ? .opacity
            : .touchBarRise(travel: bottom + height)
        return TouchBarShelf(full: full, bottom: bottom)
            // Above every row, the tool buttons included, while both cross the window: the
            // row rises behind the display as the keyboard opens, and the popup stands at
            // the keyboard's edge — it stays on top of it all.
            .transition(rise)
            .transaction { $0.animation = reduceMotion ? nil : DeskMotion.toolsRise }
            .zIndex(1)
    }

    // MARK: Filling the phone

    @ViewBuilder private func floatingControls(_ layout: Layout) -> some View {
        let landscape = layout.touch.width > layout.touch.height
        let top = layout.insets.top + (landscape ? 8 : 6)
        let pill = HStack(spacing: layout.touch.width < 440 ? 2 : 4) {
            tool("eye.slash", "Hide controls", tint: .white) { hideControls() }
            tool("keyboard", "Keyboard", tint: .white) { typingFromFocus = false; typing.toggle() }
            if savedPassword != nil {
                tool(biometrySymbol, "Type password with \(biometryName)", tint: .white) { typePasswordWithBiometrics() }
            }
            // Only while there is something to paste: the disc is the app's own now, and
            // without the gate a clipboard with nothing in it left a dead disc behind
            // (the system button, which used to hide itself, is invisible under it).
            if UIPasteboard.general.hasStrings {
                pasteTool
            }
            if zoomAvailable {
                tool(zoomed ? "minus.magnifyingglass" : "plus.magnifyingglass", zoomed ? "Zoom out" : "Zoom in", tint: zoomed ? Desk.accentLight : .white) { zoomed.toggle() }
            }
            tool("info.circle", "Details", tint: .white) { openDetails() }
            Rectangle().fill(Color.white.opacity(0.3)).frame(width: 1, height: 22).padding(.horizontal, 4)
            // No Pause button here: pausing is under the Shut down dialog's "Pause Instead",
            // where the Mac is stopped by hand, and the pill keeps the tools used while it
            // runs.
            tool("power", "Shut down", tint: Desk.bad) { stopTapped() }
                // Where the pressed button is, for the prompt to hang from.
                .background(GeometryReader { g in
                    Color.clear.preference(key: StopAnchorKey.self, value: g.frame(in: .global))
                })
        }
        .padding(.horizontal, 8)
        .frame(height: 50)
        // Settings › Appearance's Liquid Glass: on, the pill takes the system's glass
        // (`glassEffect`, iOS 26) in place of the thin material behind it.
        .deskGlass(in: Capsule(), liquid: liquidGlass)
        // Where the pill sits: beside the Mac when there is room, at the top while
        // landscape, and at the bottom upright.
        let y = layout.barY ?? (landscape ? top + 25 : layout.touch.height - layout.insets.bottom - 34)
        let gone = controlsHidden || typing
        if landscape {
            // The hide is the bring-up run backwards: the pill climbs back up out of the
            // edge it rose from — the same travel the rise's move gives it, the rise's own
            // curve with it — and mounted rather than removed, so no removal can cut the
            // motion short the way the instant disappear did. With no fade to cover it,
            // the travel clears the pill wholly above the window's top edge. Gone, it
            // answers nothing.
            pill
                .position(x: layout.touch.midX, y: y)
                .offset(y: gone ? -(y + 26) : 0)
                .allowsHitTesting(!gone)
                .accessibilityHidden(gone)
                .animation(reduceMotion ? nil : DeskMotion.toolsRise, value: gone)
        } else {
            // The transition sits on the positioned pill — the conditional's own view: inside
            // `.position` the hide took the pill away with no animation at all, while the rise
            // slid it in. Outermost, the hide plays the move back out as the rise plays it in.
            if !controlsHidden && !typing {
                pill
                    .position(x: layout.touch.midX, y: y)
                    .transition(reduceMotion ? .opacity : .move(edge: .bottom))
            }
        }
        if zoomed { zoomMap(layout) }
    }

    /// The whole screen, small, with where the zoomed view is on it.
    private func zoomMap(_ layout: Layout) -> some View {
        let width: CGFloat = 112, height = width / displayAspect
        let viewW = min(layout.touch.width / layout.screen.width, 1) * width
        let viewH = min(layout.touch.height / layout.screen.height, 1) * height
        let left = (-layout.screen.minX / layout.screen.width) * width
        let top = (-layout.screen.minY / layout.screen.height) * height
        return ZStack(alignment: .topLeading) {
            Color.black
            if let map { Image(uiImage: map).resizable() }
            RoundedRectangle(cornerRadius: 3).stroke(Color.white, lineWidth: 1.5)
                .frame(width: viewW, height: viewH)
                .offset(x: left, y: top)
        }
        .frame(width: width, height: height)
        .clipShape(RoundedRectangle(cornerRadius: 9, style: .continuous))
        .padding(3)
        .deskGlass(in: RoundedRectangle(cornerRadius: 12, style: .continuous))
        .position(x: layout.touch.width - width / 2 - 15, y: layout.insets.top + height / 2 + 20)
        .allowsHitTesting(false)
    }

    /// Keeps the pointer in view: the view moves when the pointer nears its edge.
    private func followPointer() async {
        var tick = 0
        while !Task.isCancelled {
            var x: Int32 = 0, y: Int32 = 0
            if henge_vm_pointer(&x, &y) == 0 {
                moveZoom(toward: CGPoint(x: CGFloat(x) / CGFloat(displayPixels.width), y: CGFloat(y) / CGFloat(displayPixels.height)))
            }
            if tick % 60 == 0, let image = MacPreview.capture(width: 224, height: Int(224 / displayAspect)) { map = UIImage(cgImage: image) }
            tick += 1
            try? await Task.sleep(nanoseconds: 33_000_000)
        }
    }

    private func moveZoom(toward p: CGPoint) {
        // How much of the screen the view shows, and a margin inside that.
        let shownX = shown.width, shownY = shown.height
        let reachX = shownX * 0.3, reachY = shownY * 0.3
        var c = zoomCentre
        if p.x < c.x - reachX { c.x = p.x + reachX } else if p.x > c.x + reachX { c.x = p.x - reachX }
        if p.y < c.y - reachY { c.y = p.y + reachY } else if p.y > c.y + reachY { c.y = p.y - reachY }
        c.x = min(max(c.x, shownX / 2), 1 - shownX / 2)
        c.y = min(max(c.y, shownY / 2), 1 - shownY / 2)
        guard c != zoomCentre else { return }
        withAnimation(.linear(duration: 0.08)) { zoomCentre = c }
    }

    // MARK: The typing loupe

    /// The piece of the Mac's screen the loupe shows, as a share of the whole screen:
    /// just under a third across — less magnification than the quarter it was, so the
    /// line being typed reads big without the zoom running away with it, and the text
    /// before and after the pointer stays in the picture.
    private static let loupeShare = CGSize(width: 0.32, height: 0.32)

    /// The loupe's width: a bit under half the screen across (or as much of its height as
    /// the loupe's shape fits), big enough to read what is typed, small enough to leave
    /// the Mac's own picture room around it, and the same in the loupe and in its capture.
    private static func loupeWidth(full: CGSize, aspect: CGFloat) -> CGFloat {
        max(200, min(full.width, full.height * aspect) * 0.42)
    }

    /// The room the loupe has: the screen above the keyboard, less the Touch Bar's popup and
    /// the gap it keeps over the keyboard when one is there. Before the guest's Touch Bar is
    /// present (the helper has not answered, no strip has come) the loupe sits right over the
    /// keyboard and rises when the bar comes in. `touchBar` is the observed relay, so the room
    /// is laid out again as the bar arrives and the loupe moves up with it.
    private func loupeRoom(_ layout: Layout) -> CGRect {
        let relay = touchBar
        // The popup's place held while the loupe fades out with the keyboard (`loupeShown`),
        // so its last frames do not drop the popup's height in one step.
        let bar = (typing || loupeShown) && touchBarOn && relay.ready
            ? TouchBarShelf.height(full: layout.touch.size, strip: relay.strip ?? relay.lastStrip) + TouchBarShelf.gap + 8 : 0
        return CGRect(x: 0, y: layout.insets.top, width: layout.touch.width,
                      height: max(layout.touch.height - layout.insets.top - layout.insets.bottom - bar, 120))
    }

    /// The zoom popup's shape again, turned inside out: the map showed the whole screen
    /// small, with the zoomed view marked on it; this shows a zoomed piece large, with
    /// nothing marked — the piece is the point. It sits just above the keyboard (and the
    /// Touch Bar's popup, when it is up), anchored to the bottom of the room they
    /// leave so it never hides under them, and it is mounted and driven by its own
    /// opacity and scale (`loupeShown`, `loupeWanted`), so closing the keyboard plays its
    /// small shrink and fade out while the keyboard slides away instead of the view
    /// popping out in one frame; `.onChange(of: loupeActive)` stops its capture, and
    /// zooming in hides it, so the map takes the corner. It wears the guest display's own
    /// outline — the same faint rim the screen itself has — instead of a panel of glass
    /// around it.
    @ViewBuilder private func typingLoupe(_ layout: Layout) -> some View {
        // Landscape is the only layout whose whole screen fills the device without zoom;
        // checking the layout directly keeps the loupe out of portrait after any rotation.
        if layout.fillsPhone {
            let room = loupeRoom(layout)
            let width = min(Self.loupeWidth(full: layout.touch.size, aspect: displayAspect), room.height * displayAspect)
            let height = width / displayAspect
            let shown = loupeShown && loupeWanted
            ZStack(alignment: .topLeading) {
                Color.black
                if let loupeImage {
                    Image(uiImage: loupeImage).resizable().interpolation(.high)
                }
            }
            .frame(width: width, height: height)
            .clipShape(RoundedRectangle(cornerRadius: 9, style: .continuous))
            // The guest display's outline: the same faint rim, no thicker here than there.
            .overlay {
                RoundedRectangle(cornerRadius: 9, style: .continuous).stroke(Color.white.opacity(0.16), lineWidth: 0.5)
            }
            // Its own animation on the flag, so it plays both ways however the keyboard
            // was closed — the keyboard's own hide key or the pill's button. In on the
            // panel spring; out quicker than the keyboard's own minimize, so it has faded
            // before the keyboard reaches the bottom instead of sitting there for the last
            // of the spring.
            .scaleEffect(shown ? 1 : 0.92)
            .opacity(shown ? 1 : 0)
            .position(x: layout.touch.midX, y: room.maxY - height / 2 - 10)
            // A drag inside the loupe slides the piece it shows: the picture moves with
            // the finger like a map, one full width of the loupe moving the piece one
            // piece-width across the Mac's screen, and it stays where it was scrolled
            // until a double tap or the keyboard closes. The slide continues from where
            // the piece already is — the pan the gesture began with, held by the gesture
            // state — so a second drag never resets it toward its place. A double tap
            // eases the piece back to its place (the loop's `loupeReturnFrom` ease, so
            // the capture travels with it). At the login screen neither does anything —
            // the loupe is pinned to the password box there.
            .gesture(DragGesture(minimumDistance: 6)
                .updating($loupeDragBase) { value, state, _ in
                    guard !loginLoupe else { return }
                    if state == nil { state = loupePan }
                    loupeReturnFrom = nil
                    let base = state ?? loupePan
                    loupePan = CGSize(width: base.width - value.translation.width / width * Self.loupeShare.width,
                                      height: base.height - value.translation.height / height * Self.loupeShare.height)
                })
            .simultaneousGesture(TapGesture(count: 2).onEnded {
                guard !loginLoupe, loupePan != .zero else { return }
                loupeReturnFrom = loupePan
                loupeReturnStart = Date()
            })
            .animation(reduceMotion ? nil : shown ? DeskMotion.panel : DeskMotion.loupeOut, value: shown)
            .allowsHitTesting(shown)
            .accessibilityHidden(!shown)
        }
    }

    /// The loupe's picture, kept fresh while the keyboard is up: the piece of the Mac's
    /// screen where the loupe opened, drawn straight from that piece of the screen at the
    /// size the loupe draws it, so what is being typed shows as it is typed and stays
    /// sharp. A drag inside the loupe slides the piece it shows (`loupePan`); at the
    /// login screen nothing is read but the screen's bottom centre — the password box —
    /// until the user is in. The picture is taken again when the guest has drawn a new
    /// frame — a still screen costs nothing — and the GPU draws it
    /// (`hv_pvg_metal_snapshot_region`), so a frame is never caught half drawn: that
    /// tearing was the flicker the loupe showed on the surfaces that move. The region
    /// is the same share of the screen the crop was, with the guest's pointer left out of
    /// it (the engine's `with_cursor` 0); the loupe only runs while typing,
    /// on a 33 ms tick, and a snapshot that fails (nothing drawn yet) leaves the last
    /// picture standing rather than blanking the popup.
    private func followTypingLoupe() async {
        var frames = henge_vm_gpu_frames()
        var havePicture = false
        var lastPan = CGSize(width: -1, height: -1)
        /// Whether the last picture that made it to the loupe was lit: a black capture
        /// after a lit one is the GPU's surface mid-change, not the screen, and the last
        /// picture stands instead.
        var lastLit = false
        while !Task.isCancelled {
            var x: Int32 = 0, y: Int32 = 0
            let havePointer = henge_vm_pointer(&x, &y) == 0
            let pointerPlace = havePointer
                ? Self.loupeCentre(for: CGPoint(x: CGFloat(x) / CGFloat(displayPixels.width),
                                                y: CGFloat(y) / CGFloat(displayPixels.height)))
                : loupeCentre
            let login = loginLoupe
            if loupeActive {
                // The loupe opens when the pointer is in the lower half of the display —
                // the half the keyboard usually covers — or at the login screen, wherever
                // the pointer is. A Mac that reports no pointer (the guest hides it) still
                // opens it, looking at the middle, as it did before the rule. The pointer
                // is read every tick until it opens, so a keyboard opened before the
                // field is tapped opens the loupe once the pointer is there; once it has
                // opened for this keyboard it stays for it, since typed text hides the
                // cursor and the guest parks it at the screen's corner, and a later
                // reading of that corner must not hide it again.
                if login || !havePointer || CGFloat(y) >= CGFloat(displayPixels.height) / 2 {
                    loupeWanted = true
                }
                // It stands still where it opened, not following the pointer: after the
                // field is being typed in, the parked cursor sat at 0, 0 and following
                // it dragged the picture away from the field. At the login screen it
                // only ever looks at the bottom centre, where the password box is, and
                // any slide is dropped: from the moment the login screen shows until
                // the user is in, the loupe records that one place and nothing else.
                let centre: CGPoint
                if login {
                    if loupePan != .zero { loupePan = .zero }
                    loupeReturnFrom = nil
                    centre = Self.loupeCentre(for: CGPoint(x: 0.5, y: 1.0))
                } else {
                    if loupeHome == nil, havePointer { loupeHome = pointerPlace }
                    centre = loupeHome ?? pointerPlace
                }
                // The double tap's return: the piece glides home on a cubic ease-out
                // over `loupeReturnSeconds` — quick to start, settling gently on its
                // place — re-capturing as it travels. A new drag clears it, so
                // scrolling keeps its place.
                if let from = loupeReturnFrom {
                    let p = min(Date.now.timeIntervalSince(loupeReturnStart) / Self.loupeReturnSeconds, 1)
                    if p >= 1 {
                        loupePan = .zero
                        loupeReturnFrom = nil
                    } else {
                        let eased = 1 - pow(1 - p, 3)
                        loupePan = CGSize(width: from.width * (1 - eased), height: from.height * (1 - eased))
                    }
                }
                // No frame is cropped while the loupe is hidden: not wanted (the
                // pointer was above the lower half), or the page is not the one that
                // draws it (an upright window whose display does not fill it, or the
                // zoom map in its corner). Its picture is taken again when it next shows,
                // so nothing stale can appear. The window's size is not read until it
                // has been laid out (zero), and then nothing is put away yet.
                if loupeShown && loupeWanted && (fullSize == .zero || fullSize.width > fullSize.height || displaySwapped) {
                    let drawn = henge_vm_gpu_frames()
                    let pan = loupePan
                    // A changed slide re-captures too, so the piece keeps moving while
                    // the guest's screen stands still.
                    if !havePicture || drawn != frames || pan != lastPan {
                        frames = drawn
                        lastPan = pan
                        // The loupe is drawn at the screen's own scale, so the region is
                        // sampled at that many pixels and stays sharp. The slide moves
                        // the piece from its centre, held inside the screen like the
                        // centre itself is.
                        let width = max(1, Int((Self.loupeWidth(full: fullSize, aspect: displayAspect) * displayScale).rounded()))
                        let height = max(1, Int((CGFloat(width) / displayAspect).rounded()))
                        let look = Self.loupeCentre(for: CGPoint(x: centre.x + pan.width,
                                                                 y: centre.y + pan.height))
                        let region = CGRect(x: look.x - Self.loupeShare.width / 2,
                                            y: look.y - Self.loupeShare.height / 2,
                                            width: Self.loupeShare.width, height: Self.loupeShare.height)
                        // Off the main thread: the crop waits for the GPU's frame, and the
                        // keyboard must not wait with it.
                        let image = await Task.detached(priority: .userInitiated) {
                            MacPreview.capture(region: region, width: width, height: height, withCursor: false)
                        }.value
                        if let image {
                            let fresh = UIImage(cgImage: image)
                            // A capture that reads black through and through after a lit
                            // one is the GPU's surface mid-change, not the screen: the
                            // last picture stands instead of the loupe going black. A
                            // genuinely dark screen keeps its own black (the last
                            // picture was black too, so the pair agrees).
                            let black = MacPreview.isBlack(image)
                            if !havePicture || !black || !lastLit {
                                // The first picture is animated, so it rides the loupe's own
                                // transition in. A later frame is swapped plain: under an
                                // animation the Image crossfades the old picture into the
                                // new one, and at 30 fps that blended consecutive guest
                                // frames into a smear instead of showing the screen as it is.
                                if havePicture {
                                    loupeImage = fresh
                                } else {
                                    withAnimation(reduceMotion ? nil : DeskMotion.panel) { loupeImage = fresh }
                                }
                                havePicture = true
                                lastLit = !black
                            }
                        }
                    }
                } else {
                    havePicture = false
                }
            } else {
                // Between keyboards: keep the centre at the pointer's place, so the next
                // loupe opens looking at what the pointer is over.
                if havePointer { loupeCentre = pointerPlace }
            }
            try? await Task.sleep(for: .milliseconds(33))
        }
    }

    /// The loupe's centre for a pointer place: the pointer itself, pushed back inside
    /// the screen by half the piece, so the piece never shows past an edge — at a corner
    /// the held-in centre is what keeps the caret in the picture.
    private static func loupeCentre(for pointer: CGPoint) -> CGPoint {
        CGPoint(x: min(max(pointer.x, loupeShare.width / 2), 1 - loupeShare.width / 2),
                y: min(max(pointer.y, loupeShare.height / 2), 1 - loupeShare.height / 2))
    }

    // MARK: Status

    private var phase: String {
        switch state {
        case 0: return bootFailure == nil ? "Starting…" : "Not started"
        case 1: return userCode ? "macOS is running" : "Booting"
        case 3: return "Finishing shutdown…"
        default: return "Stopped (\(String(cString: henge_vm_exit_reason())))"
        }
    }

    /// The phase heading's symbol, as every block heading carries one: the Mac up or on
    /// its way up is the power switch, one that never got there is the crossed circle.
    private var phaseSymbol: String {
        switch state {
        case 1: return userCode ? "laptopcomputer" : "power"
        case 0, 3: return "power"
        default: return "xmark.circle"
        }
    }

    /// The Details page's backdrop follows the Mac as it runs: the guest framebuffer is
    /// captured off the main thread (never the saved home preview) and taken again while
    /// the page stays open, so the blur behind it is the booted Mac's own screen.
    private func followDetailsBackdrop() async {
        while !Task.isCancelled {
            let width = 192
            let height = max(1, Int((CGFloat(width) / displayAspect).rounded()))
            let image = await Task.detached(priority: .utility) {
                MacPreview.capture(width: width, height: height)
            }.value
            if let image, !Task.isCancelled {
                detailsBackdrop = UIImage(cgImage: image)
            }
            try? await Task.sleep(for: .seconds(1))
        }
    }

    private func refreshDetails() {
        cpusOn = henge_vm_cpus_on()
        framesOut = henge_vm_net_frames(1)
        framesIn = henge_vm_net_frames(0)
        var requests: UInt64 = 0, replies: UInt64 = 0, drops: UInt64 = 0
        henge_vm_dhcp(&requests, &replies, &drops)
        dhcpText = "\(requests) out · \(replies) in · \(drops) RX drops"
        helperRunning = Sharing.helperRunning
        helperVersion = Sharing.helperVersion
        log = HengeLog.recentLines(30)
    }

    /// The pause alert: its title, the flag that shows it, and its message. The title interpolated mac.name and the
    /// message a nil-coalesce, with the flag as an inline Binding -- three computations in one alert call, which is
    /// what Swift 6 will not type-check (MacSettingsView.swift:136 for the plain version of the same shape).
    private var pauseTitle: String { "\(mac.name) could not be paused" }
    private var showingPauseError: Binding<Bool> {
        Binding(get: { pauseError != nil }, set: { if !$0 { pauseError = nil } })
    }
    private var pauseMessage: String { "\(pauseError ?? ""). The Mac keeps running." }

    /// The Details sheet's numbers. Conversions, conditionals and String(format:) in a row value are
    /// the same shape, so each one is computed here and the rows only read a String.
    private var cpusOnText: String { "\(cpusOn) of \(bootCPUs > 0 ? bootCPUs : cpus)" }
    private var blocksText: String { String(format: "%.1f M/s", blocksPerSecond / 1e6) }
    private var upText: String { "\(Int(Date().timeIntervalSince(started))) s" }
    private var brightnessText: String { "\(Int(screenBrightness * 100))%" }
    private var scrollSpeedText: String { String(format: "%.1f×", scrollSpeed) }
    private var networkText: String { "\(framesOut) out · \(framesIn) in" }

    /// The Details page's backdrop: the booted Mac's own frame, blurred by the same 40 the
    /// status screens' backdrop uses, under two thin materials and the wash. A Metal layer
    /// drops out of SwiftUI's materials, so the live session behind cannot serve as the blur
    /// — the frame is captured from the guest framebuffer instead, never the saved home
    /// preview, and the page is pitch black until the first frame arrives. The top edge draws
    /// the same stack, so its fade matches the tinted blur behind the page.
    private var detailsBackground: some View {
        ZStack {
            Color.black
            if let detailsBackdrop {
                Image(uiImage: detailsBackdrop)
                    .resizable()
                    .scaledToFill()
                    .frame(maxWidth: .infinity, maxHeight: .infinity)
                    .clipped()
                    .blur(radius: 40)
            }
            Rectangle().fill(.thinMaterial)
            Rectangle().fill(.thinMaterial)
            Color.black.opacity(colorScheme == .dark ? 0.62 : 0.86)
        }
    }

    private var details: some View {
        NavigationStack {
            ZStack {
                detailsBackground
                    .ignoresSafeArea()
                    .allowsHitTesting(false)
                ScrollView {
                VStack(spacing: 0) {
                    DeskSubtitle("Details", key: "details",
                                 travel: Desk.titleCollapse,
                                 threshold: Desk.titleCollapse * Desk.titlePinFraction,
                                 reportKey: "details",
                                 pinTo: Desk.detailsPinTop)

                    DeskHeading(phase, symbol: phaseSymbol)
                    VStack(spacing: 0) {
                        SettingsValueRow(title: "CPUs on", value: cpusOnText, rolls: detailsSettled)
                        SettingsDivider()
                        SettingsValueRow(title: "Device temperature", value: Self.thermalLabel(thermalState), rolls: detailsSettled)
                        SettingsDivider()
                        SettingsValueRow(title: "Translated code", value: blocksText, rolls: detailsSettled)
                        SettingsDivider()
                        SettingsValueRow(title: "Network", value: networkText, rolls: detailsSettled)
                        SettingsDivider()
                        SettingsValueRow(title: "DHCP / Ethernet", value: dhcpText, rolls: detailsSettled)
                        SettingsDivider()
                        SettingsValueRow(title: "Running time", value: upText, rolls: detailsSettled)
                    }
                    .deskCard()

                    DeskHeading("Display", symbol: "display")
                    VStack(spacing: 0) {
                        Toggle("Color matching", isOn: $matchScreenColors)
                            .font(.system(size: 16))
                            .settingsRow()
                        SettingsDivider()
                        VStack(alignment: .leading, spacing: 6) {
                            HStack {
                                SettingsRowTitle("Brightness")
                                Spacer()
                                Text(brightnessText)
                                    .font(.system(size: 16))
                                    .foregroundStyle(Desk.dim)
                                    .contentTransition(reduceMotion ? .identity : .numericText())
                                    .animation(reduceMotion ? nil : DeskMotion.glide, value: brightnessText)
                            }
                            Slider(value: $screenBrightness, in: 0.4...1)
                        }
                        .settingsRow()
                        SettingsNote("Dims the Mac's screen only.")
                    }
                    .deskCard()

                    DeskHeading("Pointer", symbol: "cursorarrow.rays")
                    VStack(spacing: 0) {
                        VStack(alignment: .leading, spacing: 6) {
                            SettingsRowTitle("Pointer size")
                            Picker("Pointer size", selection: $cursorScale) {
                                Text("1×").tag(1)
                                Text("2×").tag(2)
                                Text("3×").tag(3)
                            }
                            .pickerStyle(.segmented)
                            .labelsHidden()
                        }
                        .settingsRow()
                        SettingsDivider()
                        Toggle("Sharp edges", isOn: $sharpCursor)
                            .font(.system(size: 16))
                            .settingsRow()
                        SettingsDivider()
                        Toggle("Hide cursor while touching", isOn: $hideTouchCursor)
                            .font(.system(size: 16))
                            .settingsRow()
                            .onChange(of: hideTouchCursor) { _, _ in henge_vm_cursor_refresh() }
                        SettingsNote("Hides the Mac's cursor while finger touches are used. It comes back whenever an external mouse is used, and hides again with the next finger touch.")
                        if Device.isPad {
                            SettingsDivider()
                            HardwareScrollPicker()
                                .font(.system(size: 16))
                                .settingsRow()
                        }
                        SettingsDivider()
                        VStack(alignment: .leading, spacing: 6) {
                            HStack {
                                SettingsRowTitle("Scroll speed")
                                Spacer()
                                Text(scrollSpeedText)
                                    .font(.system(size: 16))
                                    .foregroundStyle(Desk.dim)
                                    .contentTransition(reduceMotion ? .identity : .numericText())
                                    .animation(reduceMotion ? nil : DeskMotion.glide, value: scrollSpeedText)
                            }
                            Slider(value: $scrollSpeed, in: 0.1...1.5)
                        }
                        .settingsRow()
                        SettingsNote("Bigger can look blurry. 1× is sharpest on iPad. Scroll speed applies right away.")
                    }
                    .deskCard()

                    DeskHeading("Helper", symbol: "terminal")
                    VStack(spacing: 0) {
                        SettingsValueRow(title: "Guest Tools", value: helperRunning ? (helperVersion < Sharing.touchBarHelperVersion ? "Needs update" : "On") : "Not set up")
                        if !helperRunning {
                            SettingsNote("Open a Terminal window on the Mac. Then come back here and press Paste command. Choose Allow when macOS asks about Guest Tools and local networks. Guest Tools is required for native touch to work on macOS 27 guests.")
                            Button("Paste command") {
                                typeDetailsCommand(Sharing.setUpCommand)
                            }
                            .font(.system(size: 16, weight: .semibold))
                            .foregroundStyle(Desk.accentLight)
                            .settingsRow()
                            .contentShape(Rectangle())
                        } else if helperVersion < Sharing.touchBarHelperVersion {
                            SettingsNote("Guest Tools is from an older Henge build, so the Mac's Touch Bar cannot be shown. Open a Terminal window on the Mac, tap Update Guest Tools here, and the update runs itself. It keeps the shared folder, the clipboard and native touch.")
                            Button("Update Guest Tools") {
                                typeDetailsCommand(Sharing.setUpCommand)
                            }
                            .font(.system(size: 16, weight: .semibold))
                            .foregroundStyle(Desk.accentLight)
                            .settingsRow()
                            .contentShape(Rectangle())
                        } else {
                            SettingsNote("Files in Files › Henge › Shared appear on the Mac. The clipboard syncs both ways. To reinstall Guest Tools, open a Terminal window on the Mac and tap Reinstall Guest Tools here; it keeps the shared folder, the clipboard and native touch.")
                            Button("Reinstall Guest Tools") {
                                typeDetailsCommand(Sharing.setUpCommand)
                            }
                            .font(.system(size: 16, weight: .semibold))
                            .foregroundStyle(Desk.accentLight)
                            .settingsRow()
                            .contentShape(Rectangle())
                        }
                        SettingsDivider()
                        Toggle("Send my copies to the Mac", isOn: $sendCopies)
                            .font(.system(size: 16))
                            .settingsRow()
                        SettingsNote("iPadOS may ask each time Henge reads a copy from another app. To stop the questions, allow Paste from Other Apps in Settings › Apps › Henge.")
                        SettingsDivider()
                        Button("Open Henge in Settings") {
                            if let url = URL(string: UIApplication.openSettingsURLString) { UIApplication.shared.open(url) }
                        }
                        .font(.system(size: 16, weight: .semibold))
                        .foregroundStyle(Desk.accentLight)
                        .settingsRow()
                        .contentShape(Rectangle())
                    }
                    .deskCard()

                    DeskHeading("Apple Account", symbol: "person.crop.circle")
                    VStack(spacing: 0) {
                        Button("Fix Apple Sign-In") {
                            typeDetailsCommand(Sharing.fixSignInCommand)
                        }
                        .font(.system(size: 16, weight: .semibold))
                        .foregroundStyle(Desk.accentLight)
                        .settingsRow()
                        .contentShape(Rectangle())
                        SettingsNote("For sign-in errors. In Terminal on the Mac: tap this and the command runs itself, then enter your password.")
                    }
                    .deskCard()

                    DeskHeading("Recent Log", symbol: "doc.plaintext")
                    VStack(spacing: 0) {
                        VStack(alignment: .leading, spacing: 2) {
                            if log.isEmpty {
                                Text("No log lines yet.")
                                    .font(.system(size: 13))
                                    .foregroundStyle(Desk.dim)
                            }
                            ForEach(Array(log.enumerated()), id: \.offset) { _, line in
                                Text(line)
                                    .font(.system(size: 10, design: .monospaced))
                                    .foregroundStyle(Desk.dim)
                                    .frame(maxWidth: .infinity, alignment: .leading)
                            }
                        }
                        .padding(17)
                    }
                    .deskCard()
                }
                .padding(.horizontal, 16)
                .padding(.top, Desk.pageTop) // the same title height as every barless page
                .padding(.bottom, 24)
                .deskColumn()
                // The cards read a little of the blurred Mac behind them: the page's
                // backdrop is its own look, and opaque grey cards over it left the blur
                // to the margins alone.
                .environment(\.deskCardFill, Desk.card.opacity(0.85))
            }
            .coordinateSpace(name: "page scroll")
            // The page's own top edge and pinned title, above the scrolling content: the
            // edge is the page's own backdrop fading (the same blurred, washed Mac the page
            // draws behind it), not a black band over it. The Done is the system's, in the
            // sheet's own bar — and the title pins up on the row that button floats on,
            // which both copies are told (the edge's copy hangs on the scroll view's top,
            // lower than the line the page's own copy travels to).
            .overlay(alignment: .top) {
                DeskPageEdge(title: "Details", pinned: detailsTitlePinned,
                             tint: Color.black.opacity(colorScheme == .dark ? 0.62 : 0.86),
                             pinnedTop: Desk.detailsPinTop,
                             backdrop: AnyView(detailsBackground))
            }
            .deskClearBar()
            // The bar's row is not the page's to respect: the content runs under the clear
            // bar, so the bar — there for the Done alone — counts none of its height in
            // the page's spacing, and the pinned title can climb to the Done's row.
            .ignoresSafeArea(edges: .top)
            .onPreferenceChange(DeskPageTitleKey.self) { info in
                detailsTitlePinned = (info["details"]?.offset ?? 0) >= Desk.titleCollapse * Desk.titlePinFraction
            }
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button("Done") { closeDetails() }
                }
            }
            }
        }
    }

    /// Opens the Details page the way the app's pages arrive (`PageArrive`): drawn from 0.9
    /// at its top-left with its frame made larger, on the page's own spring — the same
    /// entrance a tab switch plays.
    private func openDetails() {
        withAnimation(reduceMotion ? nil : DeskMotion.arrive) { showDetails = true }
    }

    /// Closes it the same way back.
    private func closeDetails() {
        withAnimation(reduceMotion ? nil : DeskMotion.arrive) { showDetails = false }
    }

    // The page needs time to leave before typing. The user presses Return in the guest.
    private func typeDetailsCommand(_ command: String) {
        closeDetails()
        Task {
            try? await Task.sleep(nanoseconds: 600_000_000)
            await Keys.typeSlowly(command)
            // The command runs itself: Return after the paste, as the user's own
            // instructions said to press.
            Keys.type("\n")
        }
    }

    // MARK: Running

    private static func thermalLabel(_ state: ProcessInfo.ThermalState) -> String {
        switch state {
        case .nominal: return "Normal"
        case .fair: return "Warm"
        case .serious: return "Hot"
        case .critical: return "Critical"
        @unknown default: return "Unknown"
        }
    }

    private func run() async {
        bootFailure = nil
        state = 0
        userCode = false
        cpusOn = 0
        blocksPerSecond = 0
        framesOut = 0
        framesIn = 0
        dhcpText = "—"
        zoomed = false
        // A guest starts with the controls out of the way; the first few starts say how
        // to bring them back, the way hiding them does. The hint itself waits for the
        // boot's screen to leave (watchFrames), so it never draws over "Mac is starting".
        controlsHidden = true
        typing = false
        showRevealHint = false
        revealHintAfterBoot = false
        if revealHintsShown < 3 {
            revealHintsShown += 1
            revealHintAfterBoot = true
        }
        zoomCentre = CGPoint(x: 0.5, y: 0.5)
        map = nil
        showWallpaperTip = false
        resumeNote = nil
        pausing = false
        pastLoginScreen = false
        while henge_vm_state() == 3 && !Task.isCancelled {
            try? await Task.sleep(nanoseconds: 100_000_000)
        }
        guard !Task.isCancelled, !closing else { return } // closed before it got to start
        UIApplication.shared.isIdleTimerDisabled = true
        HardwareMouse.shared.start()
        let ram = GuestMemory.prepare(mac)
        if ram > UInt64(mac.ramMB) {
            // Raised to macOS 27's least memory (GuestMemory.prepare says why): keep it on the Mac.
            var raised = mac
            raised.ramMB = Int(ram)
            Machines.shared.update(raised)
        }
        HengeLog.log("session", "available memory \(henge_available_memory() >> 20) MB")
        guard ram >= 1024 else {
            bootFailure = BootFailure(kind: .memory,
                                      message: "There is not room for this Mac's memory: it needs a few GB of free storage.")
            return
        }
        var buffer = [CChar](repeating: 0, count: 256)
        JITBootstrap.releaseLingeringDebugger()
        Sharing.prepare()
        MdnsBridge.shared.start()
        MacPointer.apply()
        EngineTuning.apply()
        EngineTuning.setTransCache(for: mac.id)
        guard SoftwareIdentity.prepare(mac.softwareIdentity) else {
            HengeLog.log("session", "This Mac's software identity is invalid.")
            return
        }
        henge_vm_set_display(UInt32(mac.screen.width), UInt32(mac.screen.height))
        let mm = mac.displayMM
        henge_vm_set_display_mm(UInt32(mm.width), UInt32(mm.height))
        // A device-shaped screen starts in the host's current orientation: the guest's
        // offered modes are swapped before its display driver reads the page.
        let swapped = mac.followsDeviceShape && !display.isExternal && !hostLandscape
        henge_vm_set_display_swap(swapped ? 1 : 0)
        // The display's corners are the device's own: the Mac is shown in its screen, so the
        // guest's /chosen/display-corner-radius takes the same radius the preview clips to.
        henge_vm_set_display_corner(UInt32(Device.screenCornerRadius))
        HengeLog.log("session", "screen \(mac.screen.width)x\(mac.screen.height) retina \(mac.isRetina) corner \(Int(Device.screenCornerRadius)) pt")
        if mac.reportsThisDevice {
            // The device is the default identity: this iPad, its name, chip and model identifier.
            let modelID = Device.snappedModelIdentifier(forOS: mac.osName)
            henge_vm_set_identity(Device.chipName, Device.marketingName, modelID)
            HengeLog.log("session", "About This Mac reports \(Device.marketingName) (model \(modelID))")
        } else {
            henge_vm_set_identity(nil, nil, nil)
        }
        if mac.reportsThisDevice && mac.serial == nil {
            // The machine identifier's serial is a MacBook's: give an iPad identity its own serial.
            var updated = mac
            updated.serial = MachineIdentity.randomSerial()
            Machines.shared.update(updated)
        }
        MachineIdentity.apply(mac)
        HengeLog.log("session", "identity: serial \(mac.serial ?? "from the machine identifier"), model \(mac.model ?? "from the device")")
        // The display's built-in flags and mode ladder are the 27-era driver's; a guest older
        // than Sequoia runs the old one, which misreads them (Sonoma's black regions, missing UI).
        if let os = mac.osName, let r = os.range(of: #"\d+\.\d+"#, options: .regularExpression),
           let major = Int(os[r].prefix(while: { $0.isNumber })) {
            if major < 15 {
                setenv("HV_DISPLAY_LEGACY", "1", 1)
                HengeLog.log("session", "\(os) runs the old GPU driver: the display keeps the page it read before")
            } else {
                unsetenv("HV_DISPLAY_LEGACY")
            }
        } else {
            unsetenv("HV_DISPLAY_LEGACY")
        }
        let preferredSound = (mac.soundEnabled ?? true) && getenv("HV_NO_SOUND") == nil
        var rc: Int32 = -1
        var resumed = false
        macResumed = false /* a restart after a shutdown boots from cold, whatever this session resumed before */
        var notResumed: String? /* there was a saved Mac, but it starts from cold: why */
        if InstantResume.hasSave(for: mac) {
            if let saved = InstantResume.saved(for: mac, ramMB: ram, cpus: cpus, preferredSound: preferredSound) {
                bootSound = saved.sound
                bootCPUs = saved.cpus
                henge_vm_set_sound_device(bootSound ? 1 : 0)
                HengeLog.log("resume", "picking up the Mac saved \(Int(Date().timeIntervalSince(saved.at))) s ago, \(saved.cpus) CPUs")
                let t0 = Date()
                rc = henge_vm_resume(mac.rom.path, mac.disk.path, mac.aux.path, mac.ecid, mac.seed, ram, Int32(saved.cpus),
                                     InstantResume.file(for: mac).path, saved.id, &buffer, buffer.count)
                if rc == 0 {
                    resumed = true
                    macResumed = true
                    HengeLog.log("resume", String(format: "resumed in %.1f s", Date().timeIntervalSince(t0)))
                } else {
                    notResumed = String(cString: buffer)
                    HengeLog.log("resume", "could not resume (\(notResumed!)); starting it from cold")
                    buffer = [CChar](repeating: 0, count: 256)
                }
            } else {
                notResumed = "It was saved by another version of Henge, or with another memory size."
                HengeLog.log("resume", "the saved Mac is not for this build or memory size (\(ram) MB); starting it from cold")
            }
        }
        InstantResume.discard(for: mac) /* used or out of date: the disk moves on from here */
        if rc != 0 {
            bootSound = preferredSound
            bootCPUs = cpus
            henge_vm_set_sound_device(bootSound ? 1 : 0)
            rc = henge_vm_boot(mac.rom.path, mac.disk.path, mac.aux.path, mac.ecid, mac.seed, ram, Int32(cpus), &buffer, buffer.count)
            if rc == 0, let notResumed {
                /* The starting screen's own description (`startingSubtext`): it stays as
                   long as that screen does, and the next start clears it in `run`. */
                resumeNote = "This Mac could not pick up where it was paused, so it is starting up. \(notResumed)"
            }
        }
        if rc != 0 {
            // The engine releases a failed boot's machine and allows a retry — where it
            // does not, only a restart of Henge starts another Mac, and the veil says so.
            bootFailure = BootFailure(kind: henge_vm_can_start() != 0 ? .retry : .needsRestart,
                                      message: String(cString: buffer))
            return
        }
        HengeLog.log("session", "virtual sound device \(bootSound ? "on" : "off")")
        bootRAM = ram
        QuickActions.offerPause(for: mac)
        started = Date()
        var used = mac
        used.lastUsed = started
        Machines.shared.update(used)
        var lastBlocks = henge_vm_blocks()
        var lastTime = Date()
        var lastGPUFrames = henge_vm_gpu_frames()
        var lastSwaps = henge_vm_display_swaps()
        var lastRefreshes = henge_vm_display_refreshes()
        var tick = 0
        var placedPointer = false
        while !Task.isCancelled {
            let vmState = henge_vm_state()
            if vmState != state {
                state = vmState
                if vmState == 1 { syncDisplayOrientation() }
            }
            if state == 1, zoomMode == nil { zoomMode = henge_vm_pointer_mode() == HV_POINTER_TRACKPAD }
            if state == 3 || state == 4 { /* starting, stopping, or paused while Henge is in the background */
                try? await Task.sleep(nanoseconds: 100_000_000)
                continue
            }
            // A cold boot starts with the Mac's pointer at the bottom centre, where the
            // login password field sits, so the typing loupe opens on that field.
            if state == 1, !resumed, !placedPointer {
                henge_vm_pointer_at(0.5, 1.0)
                placedPointer = true
                HengeLog.log("session", "pointer at bottom centre for the login field")
            }
            userCode = userCode || henge_vm_guest_el0() != 0
            let now = Date(), blocks = henge_vm_blocks()
            blocksPerSecond = Double(blocks &- lastBlocks) / max(now.timeIntervalSince(lastTime), 0.001)
            lastBlocks = blocks
            lastTime = now
            if showDetails { refreshDetails() }
            let heat = ProcessInfo.processInfo.thermalState
            if heat.rawValue != thermalState.rawValue {
                thermalState = heat
                HengeLog.log("session", "thermal state: \(Self.thermalLabel(heat))")
            }
            if state == 2 && pausing { break } /* paused and released: the session closes */
            // A guest that shut down for good — cleanly, from macOS's own Shut Down, or cut
            // off while shutting down — is done: close the session the way a forced shutdown
            // does (`finish`), with no stopped card to dismiss and no phantom restart. The
            // outcome is read before the close, so the veil's danger branch never sees it.
            // A restart, a panic and every other end keep the stopped card: those are news.
            if state == 2 {
                let outcome = henge_vm_exit_outcome()
                if outcome == Int32(HENGE_VM_OUTCOME_SHUTDOWN.rawValue) {
                    HengeLog.log("session", "the Mac shut down: closing the session")
                    finish()
                    break
                }
                QuickActions.clear()
                typing = false
                showDetails = false
                withAnimation(reduceMotion ? nil : DeskMotion.bounce) { confirmStop = false }
                zoomFollowing?.cancel()
                StickyKeys.shared.releaseAll()
                HardwareKeys.releaseAll()
                HardwareMouse.shared.stop()
                UIApplication.shared.isIdleTimerDisabled = false
                HengeLog.log("session", "showing stopped Mac: \(String(cString: henge_vm_exit_reason()))")
                if outcome == Int32(HENGE_VM_OUTCOME_RESTART.rawValue) && henge_vm_can_start() != 0 {
                    bootAttempt += 1
                }
                break
            }
            tick += 1
            if tick % 10 == 0 {
                let gpuFrames = henge_vm_gpu_frames()
                let swaps = henge_vm_display_swaps()
                let refreshes = henge_vm_display_refreshes()
                let sent = henge_vm_net_frames(1), received = henge_vm_net_frames(0)
                var sentBytes: UInt64 = 0, receivedBytes: UInt64 = 0
                henge_vm_net_bytes(&sentBytes, &receivedBytes)
                var sendsChecksummed: UInt64 = 0, sendsWhole: UInt64 = 0, receiveBuffers: UInt64 = 0
                henge_vm_net_offload(&sendsChecksummed, &sendsWhole, &receiveBuffers)
                var slowMs: UInt64 = 0, inputMs: UInt64 = 0, loadMs: UInt64 = 0, pointerMs: UInt64 = 0, qosSwitches: UInt64 = 0
                henge_vm_efficiency(&slowMs, &inputMs, &loadMs, &pointerMs, &qosSwitches)
                let cpuMilliseconds = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID) / 1_000_000
                var mouseQueued: UInt64 = 0, mouseDelivered: UInt64 = 0, mouseDropped: UInt64 = 0
                var mouseWaiting: UInt32 = 0, mouseBuffers: UInt32 = 0
                henge_vm_mouse_counts(&mouseQueued, &mouseDelivered, &mouseDropped, &mouseWaiting, &mouseBuffers)
                let mouse = HardwareMouse.shared
                HengeLog.log("perf", "blocks/s \(String(format: "%.0f", blocksPerSecond)), GPU frames/10s \(gpuFrames &- lastGPUFrames), display swaps/10s \(swaps &- lastSwaps) refreshes/10s \(refreshes &- lastRefreshes), "
                             + "network tx \(sent), rx \(received), dns \(henge_vm_dns(0)) answered \(henge_vm_dns(2)) unanswered, "
                             + "thermal \(Self.thermalLabel(heat)), network bytes tx \(sentBytes), rx \(receivedBytes), sends checksummed here \(sendsChecksummed), of many segments \(sendsWhole), guest receive buffers \(receiveBuffers), process CPU ms \(cpuMilliseconds), "
                             + "Mac CPUs ms on efficiency cores \(slowMs) fast for input \(inputMs) fast for load \(loadMs) pointer class \(pointerMs) switches \(qosSwitches), "
                             + HengeLog.processPowerCounters()
                             + ", mouse moves in \(mouse.movesIn) out \(mouse.stepsOut) buttons \(mouse.buttonsIn) locked \(PointerLock.isLocked ? 1 : 0)"
                             + ", mouse events queued \(mouseQueued) delivered \(mouseDelivered) dropped \(mouseDropped) waiting \(mouseWaiting) guest buffers \(mouseBuffers)")
                lastGPUFrames = gpuFrames
                lastSwaps = swaps
                lastRefreshes = refreshes
                JITBootstrap.releaseLingeringDebugger()
            }
            if tick == 60 {
                // A Mac that logs in by itself never shows SecurityAgent's latch: by the
                // time the desktop is up, it is past the login screen all the same.
                if !atLoginScreen { pastLoginScreen = true }
                if !stillWallpaperTipShown {
                    stillWallpaperTipShown = true
                    showWallpaperTip = true
                    DispatchQueue.main.asyncAfter(deadline: .now() + 10) { showWallpaperTip = false }
                }
            }
            if tick % 30 == 0 { HengeLog.logFootprint("session") } // how close to the limit, for a memory kill leaves no crash report
            if tick % 60 == 0 { MacPreview.save(for: mac, aspect: displayAspect) }
            try? await Task.sleep(nanoseconds: 1_000_000_000)
        }
    }

    private func stopTapped() {
        // Still starting: macOS has no apps to close and does not answer its power button
        // yet, so the press ends the Mac at once, with no question to answer.
        if !screenIn { finish(); return }
        if state == 1 {
            withAnimation(reduceMotion ? nil : DeskMotion.bounce) { confirmStop = true }
        } else { close() }
    }

    /// Asks macOS to shut down with its virtual power button. macOS closes its apps and flushes
    /// its disks itself, so the next start has no unexpected-shutdown note to recover from.
    /// `waitForShutdown` offers the force only if it does not finish.
    private func shutDown() {
        // The power button is a guest's to answer: while it is still starting there is no
        // one to answer it, and the Mac would spin on the card until Force.
        guard state == 1, screenIn else { finish(); return }
        typing = false
        showDetails = false
        // The prompt's own dismissal (the answer's button wrapped it); the same bounce
        // here, reversed, for the paths that reach the state without the card up.
        withAnimation(reduceMotion ? nil : DeskMotion.bounce) { confirmStop = false }
        zoomFollowing?.cancel()
        StickyKeys.shared.releaseAll()
        HardwareKeys.releaseAll()
        HardwareMouse.shared.releaseButtons()
        MacPreview.saveNow(for: mac, aspect: displayAspect)
        if henge_vm_power_button() != 0 {
            finish() /* the guest would not take the press: the old path is all that is left */
            return
        }
        shuttingDown = true
        HengeLog.log("session", "asked macOS to shut down")
        shutdownTask?.cancel()
        shutdownTask = Task { await waitForShutdown() }
    }

    private func waitForShutdown() async {
        for _ in 0..<360 { /* 90 s: macOS 27 can take a while to close its apps */
            if Task.isCancelled { return }
            if henge_vm_state() != 1 { shuttingDown = false; return }
            /* macOS's own last screen is "macOS is shutting down": the guest has halted
               every CPU there, and the engine's state follows a moment later. Watching the
               CPUs too keeps that moment from reading as a shutdown that never comes. */
            if henge_vm_cpus_on() == 0 {
                try? await Task.sleep(nanoseconds: 2_000_000_000)
                if Task.isCancelled { return }
                if henge_vm_state() != 1 { shuttingDown = false; return }
                HengeLog.log("session", "every CPU is off but the engine still says it runs: cutting the power")
                finish()
                return
            }
            try? await Task.sleep(nanoseconds: 250_000_000)
        }
        /* The shutdown card offers Force itself, so this only logs: raising the dialog here would
           present it over a card the user can already act on. */
        HengeLog.log("session", "macOS did not shut down within 90 s; the card offers Force Shut Down")
    }

    private func forceShutDown() {
        shutdownTask?.cancel()
        shutdownTask = nil
        shuttingDown = false
        HengeLog.log("session", "forcing the Mac off")
        finish()
    }

    /// Backs out of a clean shutdown that is not finishing -- an app holding the guest up
    /// ("Safari is stopping shutdown"), for instance -- and hands the Mac back. Dropping
    /// Henge's card alone would leave the guest's own Retry/Cancel dialog up with nobody to
    /// answer it, so Escape tells the guest to cancel too: that is the dialog's Cancel key,
    /// and with no dialog up it is an ordinary Escape to the app in front. The wait stops
    /// with it, so nothing here cuts the power a moment later on its own.
    private func cancelShutDown() {
        shutdownTask?.cancel()
        shutdownTask = nil
        shuttingDown = false
        confirmForce = false
        HengeLog.log("session", "cancelled the shutdown the user asked for; the Mac stays on")
        if henge_vm_state() == 1 {
            henge_vm_key_hid(0x29, 1) /* Escape: the guest dialog's Cancel */
            henge_vm_key_hid(0x29, 0)
        }
    }

    /// Saves the Mac as it is and closes it; starting it again picks it up there (InstantResume.pauseAndRelease).
    private func pauseTapped() {
        pauseWanted = false
        let now = henge_vm_state()
        guard (now == 1 || now == 4) && bootRAM > 0 && !pausing else { return }
        pausing = true
        typing = false
        showDetails = false
        // The prompt's own dismissal, as in shutDown.
        withAnimation(reduceMotion ? nil : DeskMotion.bounce) { confirmStop = false }
        zoomFollowing?.cancel()
        StickyKeys.shared.releaseAll()
        HardwareKeys.releaseAll()
        HardwareMouse.shared.releaseButtons()
        MacPreview.saveNow(for: mac, aspect: displayAspect)
        InstantResume.pauseAndRelease(mac, ramMB: bootRAM, cpus: bootCPUs, sound: bootSound) { reason in
            if let reason {
                pausing = false
                pauseError = reason
                return
            }
            QuickActions.clear()
            var used = mac
            used.lastUsed = Date()
            Machines.shared.update(used) /* and the Home screen, which cannot see the save, shows Resume */
            close()
        }
    }

    /// The Home Screen's Pause Mac arrives while Henge comes to the foreground; pausing needs it there (the GPU).
    private func pauseOnceInForeground() async {
        for _ in 0..<50 where UIApplication.shared.applicationState == .background {
            try? await Task.sleep(nanoseconds: 100_000_000)
        }
        guard pauseWanted else { return }
        if UIApplication.shared.applicationState == .background {
            pauseWanted = false
            HengeLog.log("resume", "Pause Mac: Henge did not come to the foreground")
            return
        }
        pauseTapped()
    }

    private func pausingCard(_ full: CGSize) -> some View {
        ZStack {
            Color.black.opacity(0.45).contentShape(Rectangle()).onTapGesture {} /* nothing reaches the Mac meanwhile */
            VStack(spacing: 12) {
                ProgressView().tint(.white).controlSize(.large)
                Text("Pausing \(mac.name)…").font(.headline)
                Text("Saving its memory to storage, so it picks up right here next time.")
                    .font(.subheadline).foregroundStyle(.white.opacity(0.7)).multilineTextAlignment(.center)
            }
            .foregroundStyle(.white)
            .padding(24)
            .frame(maxWidth: 340)
            .background(Color(white: 0.10), in: RoundedRectangle(cornerRadius: 22))
        }
        .frame(width: full.width, height: full.height)
        .transition(.opacity)
        .accessibilityIdentifier("pausing-mac")
    }

    private func shuttingDownCard(_ full: CGSize) -> some View {
        VStack(spacing: 12) {
            ProgressView().tint(.white).controlSize(.large)
            Text("Shutting down \(mac.name)…").font(.headline)
            Text("macOS is closing its apps and saving its state.")
                .font(.subheadline).foregroundStyle(.white.opacity(0.7)).multilineTextAlignment(.center)
            /* The card is the way out: the 90 s timeout's dialog waited behind it (the card
               covers the screen), so a guest that never finishes -- panicked on the way out, say --
               spun here for ever with nowhere to tap. Force -- and the way back out, for a
               guest an app is holding up ("Safari is stopping shutdown") -- are on the card
               itself, at once. The pair is the shut-down prompt's own buttons: equal pills
               whose corners run concentric with the card's -- the card's 28 under its 16 of
               padding is 12 -- instead of the system's bordered pills, a shape of their own. */
            HStack(spacing: 10) {
                promptAction("Cancel", tint: .white, fill: .white.opacity(0.16)) { cancelShutDown() }
                promptAction("Force", tint: .white, fill: Desk.bad) { confirmForce = true }
            }
        }
        .foregroundStyle(.white)
        .padding(16)
        .frame(maxWidth: 340)
        .background(Color(white: 0.10), in: RoundedRectangle(cornerRadius: 28, style: .continuous))
        .frame(width: full.width, height: full.height)
        .accessibilityIdentifier("shutting-down-mac")
    }

    /// The shut-down question, where it was asked: a card whose top edge starts just below
    /// the pressed Shut down button — above it when there is no room under (the pill sits
    /// at a screen's bottom edge upright) — where the confirmation dialog rose at the
    /// screen's bottom, a window away from the hand that pressed it. A tap anywhere else
    /// answers nothing: the question stays until it is answered or dismissed.
    ///
    /// The card is measured (`StopPromptHeightKey`) once it has drawn, so the under-the-
    /// button test is right from the second opening on; a first opening assumes below, the
    /// safe answer while nothing has been measured yet, and the entrance's fade covers the
    /// single frame the measurement arrives in.
    @ViewBuilder private func stopPrompt(_ layout: Layout) -> some View {
        if let anchor = stopAnchor {
            let width = min(layout.touch.width - 32, 320)
            let belowTop = anchor.maxY + 10
            let room = layout.touch.height - layout.insets.bottom - 8
            let fitsBelow = stopPromptHeight <= 0 || belowTop + stopPromptHeight <= room
            let top = fitsBelow ? belowTop : anchor.minY - 10 - stopPromptHeight
            let left = min(max(anchor.midX - width / 2, layout.insets.leading + 12),
                           layout.touch.width - layout.insets.trailing - width - 12)
            // The question is mounted with the session and moves by its own state, not by a
            // transition: `.scale(anchor:)` on a transition is read across the stack — a
            // share of the screen, not of the card — so `.top` scaled about the screen's
            // top centre, and a card under the Shut down button grew out of the screen's
            // middle-left, never from above the button. A scale effect on the card is its
            // own, anchored at its own top edge (its bottom edge when it sits above the
            // button) — the bounce's origin wherever the button or the screen is.
            //
            // The dim below is the taps' own layer: it takes the taps that would have gone to
            // the session (or to the pill's other tools) while the question is up — the way
            // the confirmation dialog's shade did.
            Color.black.opacity(confirmStop ? 0.25 : 0)
                .contentShape(Rectangle())
                .onTapGesture {
                    withAnimation(reduceMotion ? nil : DeskMotion.bounce) { confirmStop = false }
                }
                .allowsHitTesting(confirmStop)
                .animation(reduceMotion ? nil : DeskMotion.bounce, value: confirmStop)
                .zIndex(2) // over the Touch Bar's popup, whose own zIndex lifts it above the rows
            VStack(alignment: .leading, spacing: 10) {
                Text("Shut down \(mac.name)?")
                    .font(.system(size: 17, weight: .semibold))
                    .foregroundStyle(.white)
                Text("macOS will shut down and save its own state, so the next start is clean. Henge asks before it turns the Mac off by force. Pausing saves the Mac as it is, to pick up where you left off.")
                    .font(.system(size: 13))
                    .foregroundStyle(Desk.dim)
                HStack(spacing: 10) {
                    promptAction("Pause Instead", tint: .white, fill: .white.opacity(0.16)) { pauseTapped() }
                    promptAction("Shut Down", tint: .white, fill: Desk.bad) { shutDown() }
                }
                .padding(.top, 4)
            }
            .padding(16)
            .frame(width: width, alignment: .leading)
            // The card's radius is a step above the page cards': its pills are the card's
            // radius under its 16 of padding, and at 22 under 16 they read as squares —
            // 28 gives the answers 12.
            .deskGlass(in: RoundedRectangle(cornerRadius: 28, style: .continuous))
            .background(GeometryReader { g in
                Color.clear.preference(key: StopPromptHeightKey.self, value: g.size.height)
            })
            // The question pops out of the pressed button with a bounce: small and transparent
            // first, then past its own size on the bounce spring before it settles — never
            // just eased into place. It grows out of the button's edge — its top when the
            // card hangs below it, its bottom when the card sits above — and leaves the same
            // spring reversed, shrinking back and fading out.
            .scaleEffect(confirmStop ? 1 : 0.6, anchor: fitsBelow ? .top : .bottom)
            .opacity(confirmStop ? 1 : 0)
            .allowsHitTesting(confirmStop)
            .accessibilityHidden(!confirmStop)
            .animation(reduceMotion ? nil : DeskMotion.bounce, value: confirmStop)
            .offset(x: left, y: top)
            .zIndex(3) // over the dim
        }
    }

    /// One of the prompt's two equal buttons, in the veil's button chrome: the fill's corners
    /// run concentric with the card's — the card's 28 under the card's 16 of padding is 12,
    /// the same arithmetic `DeskButtonStyle(corner:)` gives the page's own buttons — full
    /// width so the pair splits the card evenly, the answer's own colour on the fill.
    private func promptAction(_ label: String, tint: Color, fill: Color, action: @escaping () -> Void) -> some View {
        Button {
            withAnimation(reduceMotion ? nil : DeskMotion.bounce) { confirmStop = false }
            action()
        } label: {
            Text(label)
                .font(.system(size: 15, weight: .semibold))
                .foregroundStyle(tint)
                .frame(maxWidth: .infinity)
                .frame(height: 40)
                .background(fill, in: RoundedRectangle(cornerRadius: 12, style: .continuous))
                .contentShape(RoundedRectangle(cornerRadius: 12, style: .continuous))
        }
        .buttonStyle(.plain)
    }

    private func finish() {
        // Leaving on the user's own word: from here nothing about the Mac's end is news, so
        // the veil keeps what it was showing and the stopped card never comes up under the
        // close (a Mac stopped as it started was showing the danger sign over "starting").
        closing = true
        shuttingDown = false
        shutdownTask?.cancel()
        shutdownTask = nil
        confirmForce = false
        nativeTouch.stop()
        // Before the screen is up there is no frame to save: capturing one here reads the
        // framebuffer synchronously on the main thread, and an early boot's framebuffer is
        // mid-write — the snapshot call waits on the very CPUs being torn down, which is
        // the seconds-long hang that followed a shutdown tapped early in boot. A later
        // shutdown still saves its last frame (below, off the main thread).
        //
        // The capture itself is off the main thread, and must be: `saveNow` snapshots the
        // guest framebuffer synchronously, and run on the main thread — as it was here,
        // for every shutdown the screen was up for — that snapshot (and the JPEG encode
        // and the colour average after it) sat directly in the close animation's path:
        // the session's fade-out and Home's return both waited on it, which is the lag
        // seen on Home after a guest closed. `save(for:)` does the identical work on a
        // detached utility task; the machine is still running while it reads, and the
        // close no longer waits on it. The periodic `save` in `run` already proves the
        // detached read is safe against a running guest.
        if screenIn, state == 1 || state == 4 { MacPreview.save(for: mac, aspect: displayAspect) }
        // The engine decides whether a Mac was running: a start may still be under way
        // while the view has not polled its state yet.
        henge_vm_stop()
        InstantResume.discard(for: mac) /* turned off: nothing to pick up */
        close()
    }
}
