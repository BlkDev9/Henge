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
    @Environment(\.scenePhase) private var scenePhase
    @State private var running: VirtualMac?
    @State private var tab = Tab.macs
    @AppStorage(DeskAppearance.key) private var appearance = DeskAppearance.system
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        ZStack {
            ZStack {
                page(HomeView(running: $running, tab: $tab), .macs)
                page(InstallView(), .install)
                page(SettingsView(), .settings)
            }
            // The pill as an inset, not a bar: content ends above it instead of being cut, the
            // page runs behind it, and iPhone holds it at the bottom while iPad keeps it on top.
            .safeAreaInset(edge: Device.isPad ? .top : .bottom) {
                tabBar
                    .padding(.bottom, Device.isPad ? 0 : 4)
            }
            if let running {
                SessionView(mac: running) { self.running = nil }
                    .environment(\.colorScheme, .dark) // still dark while it fades out over a light page
                    .transition(.opacity)
            }
        }
        .background(WindowStyle(style: running != nil ? .dark : appearance.style))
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
                running = nil
                DispatchQueue.main.asyncAfter(deadline: .now() + 1) { running = mac }
            }
        }
    }

    /// One tab's page, kept alive so its state survives a switch, and faded in when its tab is
    /// chosen: TabView swaps pages without an animated transaction, so its selection never fades.
    private func page(_ content: some View, _ t: Tab) -> some View {
        content
            .opacity(tab == t ? 1 : 0)
            .allowsHitTesting(tab == t)
            .accessibilityHidden(tab != t)
            .animation(reduceMotion ? nil : DeskMotion.panel, value: tab)
            .tint(Desk.accentLight)
    }

    /// The tabs: a floating pill of the three, reading as the Desk's own glass.
    private var tabBar: some View {
        HStack(spacing: 2) {
            ForEach([Tab.macs, .install, .settings], id: \.self) { t in
                Button {
                    withAnimation(reduceMotion ? nil : DeskMotion.panel) { tab = t }
                } label: {
                    HStack(spacing: 6) {
                        Image(systemName: t.symbol)
                        // The chosen tab's semibold copy reserves the width underneath, so
                        // switching never reshapes the row: the weight change would otherwise
                        // widen the text and nudge its neighbours.
                        ZStack {
                            Text(t.title)
                                .font(.system(size: 14, weight: .semibold))
                                .hidden()
                                .accessibilityHidden(true)
                            Text(t.title)
                                .font(.system(size: 14, weight: tab == t ? .semibold : .regular))
                        }
                    }
                    .foregroundStyle(tab == t ? Desk.accentLight : Desk.dim)
                    .padding(.horizontal, 15)
                    .padding(.vertical, 7)
                    .background(tab == t ? Desk.accentLight.opacity(0.14) : Color.clear, in: Capsule())
                    .animation(reduceMotion ? nil : DeskMotion.press, value: tab)
                }
                .buttonStyle(.plain)
                .accessibilityAddTraits(tab == t ? .isSelected : [])
            }
        }
        .padding(.vertical, 4)
        // The first glyph carries its own side bearing, so the same padding reads as a smaller gap
        // at the left edge than the last label's text does at the right one. Three points more on
        // the left makes both ends look like one inset.
        .padding(.leading, 7)
        .padding(.trailing, 4)
        // A light page shows almost nothing through the thin material alone: the card tone under
        // it gives the capsule a body, and the hairline draws its edge in both appearances.
        .background(Desk.card.opacity(0.72), in: Capsule())
        // Glass over what scrolls beneath: readable over the title a page carries up, without
        // the black slab the bar used to be (the material is this pill's size, not the row's).
        .deskGlass(in: Capsule())
        .overlay(Capsule().stroke(Desk.hairline, lineWidth: 0.5))
        .padding(.top, 6)
        .padding(.horizontal, 16)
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
