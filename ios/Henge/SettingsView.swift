import SwiftUI

struct HardwareScrollPicker: View {
    @AppStorage(HardwareMouse.twoFingerScrollKey) private var twoFingerScroll = false

    var body: some View {
        Picker("Hardware scrolling", selection: $twoFingerScroll) {
            Text("Wheel steps").tag(false)
            Text("Two-finger gesture").tag(true)
        }
        .pickerStyle(.menu)
    }
}

struct SettingsView: View {
    /// Not private: the pushed pages (Engine settings) name their own destinations.
    enum Page: Hashable { case keyboard, engine }

    /// Whether this tab is the one on: its title blurs in and out as tabs change.
    var active: Bool = true
    /// Whether the page has finished arriving: its numeric readings wait for the tab
    /// switch's spring to land before they roll, as the Details page's do.
    var settled: Bool = true
    /// Bumped when the Settings pill is pressed while this tab is on: the stack pops to its top.
    var popToken: Int = 0
    /// Kept current with whether this stack sits on a pushed page: the root's scroll edge
    /// stands down while it is, so the pushed page's back button is never under it.
    @Binding var pushed: Bool
    @State private var path = NavigationPath()
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @ObservedObject private var jit = JITCoordinator.shared
    @AppStorage(JITCoordinator.autoEnableKey) private var jitAtLaunch = false
    @AppStorage(HardwareMouse.speedKey) private var mouseSpeed = 1.0
    @AppStorage(HardwareMouse.reverseKey) private var reverseScrolling = false
    @AppStorage(HardwareMouse.scrollSpeedKey) private var scrollSpeed = 0.3
    @AppStorage(MacPointer.key) private var macPointer = MacPointer.trackpad
    @AppStorage(NativeTouchSession.key) private var nativeTouch = false
    @AppStorage(VolumeClicks.inputModeKey) private var inputMode = VolumeClicks.InputMode.touchscreen
    @AppStorage(VolumeClicks.modeKey) private var volumeMode = VolumeClicks.Mode.delayHold
    @AppStorage(VolumeClicks.swapKey) private var swapButtons = false
    @AppStorage(PhysicalMouseButtons.swapKey) private var swapMouseButtons = false
    @AppStorage(EngineTuning.refreshKey) private var refreshRate = 60
    @AppStorage(EngineTuning.fastFlushKey) private var fastFlush = true
    @AppStorage(EngineTuning.wfiSpinKey) private var wfiSpin = false
    @AppStorage(EngineTuning.superblocksKey) private var superblocks = true
    @AppStorage(EngineTuning.groupsKey) private var groups = true
    @AppStorage(JITBootstrap.codeCacheKey) private var codeCacheMB = JITBootstrap.defaultCodeCacheMB
    @AppStorage(DeskAppearance.key) private var appearance = DeskAppearance.system
    @AppStorage(Desk.liquidGlassKey) private var liquidGlass = false
    @AppStorage(InstantResume.key) private var instantResume = false

    /// The second footer paragraph: how you click, given the selected input mode.
    private var inputDescription: String {
        if inputMode == .touchscreen {
            return "Tap to click once. Press and hold still to right-click, or hold and move to drag. Quickly tap with two fingers to right-click."
        }
        switch volumeMode {
        case .delayHold:
            return "Delay hold waits to see if you're holding or just clicking the volume button, which results in all clicks being ~0.5s long."
        case .tapThenDrag:
            return "Tap then drag waits to see if you're holding or just clicking the volume button, but it unconditionally sends a single click regardless of whether you tap or hold, which results in shorter clicks at the cost of sending a click before holding."
        case .intercept:
            return "Activates the camera in order to intercept volume keys properly. This causes the volume keys to behave in the same way a mouse's buttons do, but it causes higher temperatures, as the camera is always on."
        }
    }

    /// The line saying which JIT method is in use: a ternary with an interpolation, read as a String by the Text.
    private var methodNote: String {
        jit.method == .automatic ? jit.automaticDescription : "Henge uses \(jit.method.title)."
    }

    /// The code cache size, in MB: a shift inside the interpolation, so it is computed before the label sees it.
    private var codeRegionText: String { "\(JITBootstrap.jitBytes >> 20) MB, claimed once per launch" }

    /// The two memory figures. ByteText.string(UInt64(…)) in a LabeledContent value was the same overload problem as
    /// the inline byte counts in MacSettingsView, so the calls live here instead.
    private var memoryLimitText: String { ByteText.string(UInt64(Entitlements.memoryLimitAtLaunch)) }
    private var freeMemoryText: String { ByteText.string(UInt64(henge_available_memory())) }

    /// The note under the memory figures: one of two long paragraphs.
    private var memoryNote: String {
        Entitlements.increasedMemory
            ? "A Mac's memory is kept out of this limit once JIT is on. If iOS refuses that, it uses free storage instead."
            : "This install isn't signed with the increased memory limit entitlement. Reinstall Henge with a certificate that has it. Export your Mac first if the reinstall replaces the app's data."
    }

    /// What macOS reads the finger as, and what applies when.
    private var pointerNote: String {
        macPointer == .touchscreen
            ? "macOS reads the fingers as a touch screen. A tap clicks where it lands."
            : "A Magic Trackpad 2: two fingers scroll, and the Mac's gestures work."
    }

    /// The long paragraph under the performance options.
    private var performanceNote: String {
        "macOS draws a frame for every refresh: 30 Hz leaves the most of the emulated CPU to apps, at the cost of choppier animation; 60/120 Hz is smoother. Faster disk writes order them without waiting for a full sync; a sudden power loss could lose the last ones. Quicker wake keeps an idle CPU watching for work for 50 µs, at some battery cost. Grouped memory accesses check a page once for several accesses next to each other, at the cost of a little more code. Superblocks let translated code run past conditional branches. Changes apply the next time a Mac starts."
    }

    var body: some View {
        NavigationStack(path: $path) {
            ScrollViewReader { proxy in
                ScrollView {
                    VStack(spacing: 0) {
                        // The title is the page's first row and is drawn here like every
                        // other view of the page: it scrolls, pins and scales with it.
                        DeskSubtitle("Settings", key: "settings", travel: Desk.titleCollapse,
                                     threshold: Desk.titleCollapse * Desk.titlePinFraction,
                                     reportKey: "settings")
                        jitSection
                        memorySection
                        keyboardCard
                        pointerSection
                        if Device.isPad { mouseSection }
                        if !Device.isPad { trackpadSection }
                        performanceSection
                        resumeSection
                        appearanceSection
                        logCard
                    }
                    .padding(.horizontal, 16)
                    .padding(.top, Desk.pageTop)
                    .padding(.bottom, 24)
                    .deskColumn()
                    // The page's own top, padding and all: scrolled to it, the title is back
                    // under the pill at the height every page starts at.
                    .id(Self.top)
                }
                .coordinateSpace(name: "page scroll")
                .deskPage()
                .deskBarless()
                .navigationDestination(for: Page.self) { page in
                    Group {
                        switch page {
                        case .keyboard: KeyboardSettingsView()
                        case .engine: EngineSettingsView()
                        }
                    }
                    // The tab is no longer sitting on a pushed page as the pop
                    // starts, so its title comes back with it instead of appearing
                    // only once the transition has settled.
                    .background { PageLeaving { if pushed { pushed = false } } }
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
            }
        }
    }

    /// The page's own top, for the scroll the Settings pill asks for.
    private static let top = "settings top"

    // MARK: The cards

    @ViewBuilder private var jitSection: some View {
        DeskHeading("JIT", symbol: "hare")
        VStack(spacing: 0) {
            SettingsValueRow(title: "Status", value: JITBootstrap.ready ? "On" : "Off", rolls: settled)
            SettingsDivider()
            Picker("Method", selection: $jit.method) {
                ForEach(JITMethod.allCases) { Text($0.title).tag($0) }
            }
            .pickerStyle(.menu)
            .font(.system(size: 16))
            .settingsRow()
            SettingsNote(methodNote)
            SettingsDivider()
            Button("Set up JIT") { jit.showSetup = true }
                .font(.system(size: 16, weight: .semibold))
                .foregroundStyle(Desk.accentLight)
                .settingsRow()
            SettingsDivider()
            Toggle("Turn on JIT when Henge opens", isOn: $jitAtLaunch)
                .font(.system(size: 16))
                .settingsRow()
            if jitAtLaunch {
                SettingsNote("Henge connects LocalDevVPN first when it is off, and comes back.")
            }
            SettingsDivider()
            SettingsValueRow(title: "Code region", value: codeRegionText, rolls: settled)
        }
        .deskCard()
    }

    @ViewBuilder private var memorySection: some View {
        DeskHeading("Memory", symbol: "memorychip")
        VStack(spacing: 0) {
            SettingsValueRow(title: "Extra memory", value: Entitlements.increasedMemory ? "On" : "Off", rolls: settled)
            SettingsDivider()
            SettingsValueRow(title: "Henge's limit", value: memoryLimitText, rolls: settled)
            SettingsDivider()
            SettingsValueRow(title: "Free for Henge", value: freeMemoryText, rolls: settled)
            SettingsNote(memoryNote)
        }
        .deskCard()
    }

    private var keyboardCard: some View {
        VStack(spacing: 0) {
            NavigationLink(value: Page.keyboard) {
                SettingsLinkRow(title: "Keyboard")
            }
            .buttonStyle(.plain)
        }
        .deskCard()
        .padding(.top, 18)
    }

    @ViewBuilder private var pointerSection: some View {
        DeskHeading("The Mac's Pointer", symbol: "cursorarrow.rays")
        VStack(spacing: 0) {
            // The pointer choice as the segmented pill the disk size and the resolution
            // take — dragged between the two, where the menu opened a list instead.
            Picker("Mac sees", selection: $macPointer) {
                Text("Magic Trackpad 2").tag(MacPointer.trackpad)
                Text("Touch screen").tag(MacPointer.touchscreen)
            }
            .pickerStyle(.segmented)
            .labelsHidden()
            .settingsRow()
            // One line, not two: when the choice applies belongs with what it says.
            SettingsNote("\(pointerNote) Applies the next time a Mac starts.")
            SettingsDivider()
            Toggle("Native touch", isOn: $nativeTouch)
                .font(.system(size: 16))
                .settingsRow()
            SettingsNote("Native touch (experimental, macOS 27.2 or later): taps land where they touch, up to five fingers, once Guest Tools is installed. Without it, the screen stays the trackpad. Changes apply while a Mac runs.")
        }
        .deskCard()
    }

    @ViewBuilder private var mouseSection: some View {
        DeskHeading("Mouse and Trackpad", symbol: "computermouse")
        VStack(spacing: 0) {
            VStack(alignment: .leading, spacing: 4) {
                SettingsRowTitle("Pointer speed")
                Slider(value: $mouseSpeed, in: 0.5...3)
            }
            .settingsRow()
            SettingsDivider()
            HardwareScrollPicker()
                .font(.system(size: 16))
                .settingsRow()
            SettingsDivider()
            Toggle("Reverse scrolling", isOn: $reverseScrolling)
                .font(.system(size: 16))
                .settingsRow()
            SettingsDivider()
            VStack(alignment: .leading, spacing: 4) {
                SettingsRowTitle("Scroll speed")
                Slider(value: $scrollSpeed, in: 0.1...1.5)
            }
            .settingsRow()
            SettingsDivider()
            Toggle("Swap physical right and middle buttons", isOn: $swapMouseButtons)
                .font(.system(size: 16))
                .settingsRow()
            SettingsNote("Only enable this for a physical mouse whose right and middle buttons are reversed in the Mac. Touch controls stay unchanged. Restart the Mac session to apply.")
            SettingsNote("A Magic Keyboard or a Bluetooth mouse moves the Mac's pointer. Pointer speed changes apply the next time a Mac starts; scroll speed changes apply immediately.")
        }
        .deskCard()
    }

    @ViewBuilder private var trackpadSection: some View {
        DeskHeading("Trackpad", symbol: "hand.point.up.left")
        VStack(spacing: 0) {
            Picker("Input mode", selection: $inputMode) {
                Text("Touchscreen").tag(VolumeClicks.InputMode.touchscreen)
                Text("Volume buttons").tag(VolumeClicks.InputMode.volumeButtons)
            }
            .pickerStyle(.menu)
            .font(.system(size: 16))
            .settingsRow()
            if inputMode == .volumeButtons {
                SettingsDivider()
                Picker("Button mode", selection: $volumeMode) {
                    Text("Delay hold").tag(VolumeClicks.Mode.delayHold)
                    Text("Tap then drag").tag(VolumeClicks.Mode.tapThenDrag)
                    Text("Camera intercept").tag(VolumeClicks.Mode.intercept)
                }
                .pickerStyle(.menu)
                .font(.system(size: 16))
                .settingsRow()
                SettingsDivider()
                Toggle("Swap buttons", isOn: $swapButtons)
                    .font(.system(size: 16))
                    .settingsRow()
            }
            SettingsNote("Henge emulates a Magic Trackpad, so the device's touchscreen performs native macOS gestures.\n\n\(inputDescription)")
        }
        .deskCard()
    }

    @ViewBuilder private var performanceSection: some View {
        DeskHeading("Performance", symbol: "gauge")
        VStack(spacing: 0) {
            VStack(alignment: .leading, spacing: 6) {
                SettingsRowTitle("Mac refresh rate")
                Picker("Mac refresh rate", selection: $refreshRate) {
                    Text("30 Hz").tag(30)
                    Text("60 Hz").tag(60)
                    Text("120 Hz").tag(120)
                }
                .pickerStyle(.segmented)
                .labelsHidden()
            }
            .settingsRow()
            SettingsDivider()
            Toggle("Faster disk writes", isOn: $fastFlush)
                .font(.system(size: 16))
                .settingsRow()
            SettingsDivider()
            Toggle("Quicker wake from idle", isOn: $wfiSpin)
                .font(.system(size: 16))
                .settingsRow()
            SettingsDivider()
            Toggle("Grouped memory accesses", isOn: $groups)
                .font(.system(size: 16))
                .settingsRow()
            SettingsDivider()
            Toggle("Superblocks (experimental)", isOn: $superblocks)
                .font(.system(size: 16))
                .settingsRow()
            SettingsDivider()
            Picker("Code cache", selection: $codeCacheMB) {
                Text("512 MB").tag(512)
                Text("768 MB").tag(768)
                Text("1 GB").tag(1024)
                Text("1.3 GB").tag(1331)
                Text("1.5 GB").tag(1536)
                Text("1.8 GB").tag(1843)
            }
            .pickerStyle(.menu)
            .font(.system(size: 16))
            .settingsRow()
            SettingsNote("A bigger code cache empties less often and takes more memory, about 1.75 times its size in MB. Applies the next time Henge opens.")
            SettingsNote(performanceNote)
            SettingsDivider()
            NavigationLink(value: Page.engine) {
                SettingsLinkRow(title: "Engine settings")
            }
            .buttonStyle(.plain)
        }
        .deskCard()
    }

    @ViewBuilder private var resumeSection: some View {
        DeskHeading("Instant Resume", symbol: "clock.arrow.circlepath")
        VStack(spacing: 0) {
            Toggle("Resume where you left off", isOn: $instantResume)
                .font(.system(size: 16))
                .settingsRow()
            SettingsNote("A running Mac is saved to storage while Henge is away, and opening it again picks up where it was in a few seconds, even after iOS closes Henge. The save is about the size of the Mac's memory in use, compressed. The Mac pauses while Henge is in the background, so its sound stops. Experimental.")
        }
        .deskCard()
    }

    @ViewBuilder private var appearanceSection: some View {
        DeskHeading("Appearance", symbol: "circle.lefthalf.filled")
        VStack(spacing: 0) {
            VStack(alignment: .leading, spacing: 6) {
                SettingsRowTitle("Appearance")
                Picker("Appearance", selection: $appearance) {
                    ForEach(DeskAppearance.allCases) { Text($0.title).tag($0) }
                }
                .pickerStyle(.segmented)
                .labelsHidden()
            }
            .settingsRow()
            SettingsNote("System follows the \(Device.name)'s Light or Dark setting. Henge stays dark while a Mac is running.")
            SettingsDivider()
            // Off by default: the thin material stays behind the floating controls, and the
            // system's Liquid Glass takes its place only when turned on.
            Toggle("Liquid Glass", isOn: $liquidGlass)
                .font(.system(size: 16))
                .settingsRow()
            SettingsNote("Puts the system's Liquid Glass behind the session's floating pill and the tab bar, in place of the thin material. Needs iOS 26 or later; an earlier system keeps the thin material.")
        }
        .deskCard()
    }

    private var logCard: some View {
        VStack(spacing: 0) {
            ShareLink(item: HengeLog.logFileURL) {
                HStack(spacing: 8) {
                    Image(systemName: "square.and.arrow.up")
                    Text("Share henge.log").font(.system(size: 16, weight: .semibold))
                    Spacer(minLength: 8)
                }
                .foregroundStyle(Desk.accentLight)
                .settingsRow()
                .contentShape(Rectangle())
            }
        }
        .deskCard()
        .padding(.top, 18)
    }
}

// MARK: The rows
// They live in Theme.swift now, so the Engine settings and Keyboard pages (pushed from
// here) lay their rows out the same way instead of in a Form's own style.

private struct KeyboardSettingsView: View {
    @AppStorage(HardwareShortcutMapper.Shortcut.appSwitcher.defaultsKey) private var appSwitcher = false
    @AppStorage(HardwareShortcutMapper.Shortcut.quit.defaultsKey) private var quit = false
    @AppStorage(HardwareShortcutMapper.Shortcut.spotlight.defaultsKey) private var spotlight = false
    @AppStorage(KeyboardLayout.key) private var layoutRaw = KeyboardLayout.automatic.rawValue
    @AppStorage(TouchBarRelay.settingKey) private var touchBar = TouchBarRelay.defaultOn
    /// Whether the page's own title has pinned, read from its folded report: the page's
    /// top edge and pinned title are an overlay beside the scroll view, which no
    /// preference reaches, so the page passes the pin down itself.
    @State private var titlePinned = false

    var body: some View {
        ScrollView {
            VStack(spacing: 0) {
                DeskSubtitle("Keyboard", key: "keyboard", reportKey: "keyboard-settings")
                // The gap every other page keeps between its title and its first card:
                // the heading's own 18 above and 12 below, standing in this zero-spacing
                // stack — the same as every section heading in the app. Without it the
                // title sat glued to the card under it.
                DeskHeading("Layout", symbol: "keyboard")
                VStack(spacing: 0) {
                    Picker("Keyboard layout", selection: $layoutRaw) {
                        ForEach(KeyboardLayout.allCases) { Text($0.title).tag($0.rawValue) }
                    }
                    .pickerStyle(.menu)
                    .font(.system(size: 16))
                    .settingsRow()
                    SettingsNote("Henge sends every key as a USB HID keystroke, and macOS reads it through the input source selected in the guest. Automatic follows that source: the guest helper reports it to Henge, and Henge translates through the matching layout — the on-screen keyboard, a physical keyboard, and anything Henge types alike. Until the helper has reported, US stands in. Pick a layout here to translate through it instead, whatever the Mac is set to.")
                }
                .deskCard()
                DeskHeading("Touch Bar", symbol: "slider.horizontal.3")
                VStack(spacing: 0) {
                    Toggle("Show the Touch Bar above the keyboard", isOn: $touchBar)
                        .font(.system(size: 16))
                        .settingsRow()
                    SettingsNote("While a Mac runs, Henge Helper turns on the Mac's own Touch Bar simulator and streams the Touch Bar to Henge, its Control Strip and the focused app's controls, over the on-screen keyboard, taking touches back into the Mac. macOS draws it, so every Mac model has one without the hardware. The Mac may ask to allow Henge Helper under Privacy & Security › Accessibility, and the Mac's helper has to be up to date.")
                }
                .deskCard()
                DeskHeading("Shortcuts", symbol: "command")
                VStack(spacing: 0) {
                    Toggle("Control-Tab to switch apps", isOn: $appSwitcher)
                        .font(.system(size: 16))
                        .settingsRow()
                    SettingsDivider()
                    Toggle("Control-Q to quit the current app", isOn: $quit)
                        .font(.system(size: 16))
                        .settingsRow()
                    SettingsDivider()
                    Toggle("Control-Space for Spotlight", isOn: $spotlight)
                        .font(.system(size: 16))
                        .settingsRow()
                    SettingsNote("Use Control in place of Command on a physical keyboard. Hold Control and press Tab again to cycle through apps. Add Shift to cycle backwards. iOS may use Control-Space to switch keyboards.")
                }
                .deskCard()
            }
            .padding(.horizontal, 16)
            .padding(.top, Desk.contentTop(pushed: true))
            .padding(.bottom, 24)
            .deskColumn()
        }
        .coordinateSpace(name: "page scroll")
        .deskPage()
        // The page's own top edge and pinned title, above the scrolling content: the
        // root's scroll edge stands down over a pushed page, so this page draws its own.
        .overlay(alignment: .top) { DeskPageEdge(title: "Keyboard", pinned: titlePinned) }
        .deskClearBar()
        .onPreferenceChange(DeskPageTitleKey.self) { info in
            titlePinned = (info["keyboard-settings"]?.offset ?? 0) >= Desk.titleCollapse * Desk.titlePinFraction
        }
    }
}
