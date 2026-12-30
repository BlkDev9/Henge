import SwiftUI

/// One Mac: what it has, and what can be done with it.
struct MacSettingsView: View {
    @ObservedObject private var machines = Machines.shared
    @Environment(\.dismiss) private var dismiss
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var mac: VirtualMac
    @State private var confirmDelete = false
    @State private var confirmClear = false
    @State private var cleared = false
    @State private var movingExport = false
    // 3, not 4: with the Mac at 5 CPUs every CPU thread ran only 33% of the interval on an M4
    // iPad (henge.log, 2026-11-30: `cpu thread ran 33%`, kick all 795/s, TLBI posts 1.5K/s), and
    // 3 was markedly quicker in use.  The host keeps a core for translating and drawing.
    @AppStorage("henge.cpus") private var cpus = 3
    @AppStorage("henge.biometricUnlock") private var biometricUnlock = false
    @State private var guestPassword = ""
    /// The password actually stored in this device's Keychain: read when the page appears
    /// and updated only by Confirm, so typing a character does not change the saved note.
    @State private var savedPassword = ""
    /// The Confirm tap's checkmark, shown briefly after the password is stored or removed.
    @State private var confirmShown = false
    @State private var confirmTask: Task<Void, Never>?
    /// The identity the Mac's machine identifier makes, for the SMBIOS fields to show where the user
    /// has not changed one: read from the engine when the screen appears.
    @State private var generated = MachineIdentity.Generated(serial: "", boardSerial: "", modelNumber: "", uuid: "", mac: "")
    @State private var growTo: Int?
    @State private var grew = false
    /// Whether the page's own title has pinned, read from its folded report: the page's
    /// top edge and pinned title are an overlay beside the scroll view, which no
    /// preference reaches, so the page passes the pin down itself.
    @State private var titlePinned = false
    /// Whether the pushed page has landed: its memory and CPU figures wait for the push
    /// to finish before they roll, as the Details page's readings do after its arrival.
    @State private var settled = false
    init(mac: VirtualMac) { _mac = State(initialValue: mac) }

    var body: some View {
        ScrollView {
            VStack(spacing: 0) {
                DeskSubtitle(mac.name, key: "mac", reportKey: "mac-settings")
                nameSection
                memorySection
                processorsSection
                aboutSection
                screenSection
                unlockSection
                storageSection
                DeskHeading("Manage", symbol: "wrench.and.screwdriver")
                manage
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
        .overlay(alignment: .top) { DeskPageEdge(title: mac.name, pinned: titlePinned) }
        .deskClearBar()
        .onPreferenceChange(DeskPageTitleKey.self) { info in
            titlePinned = (info["mac-settings"]?.offset ?? 0) >= Desk.titleCollapse * Desk.titlePinFraction
        }
        .onAppear {
            let stored = GuestPassword.load(for: mac.id) ?? ""
            guestPassword = stored
            savedPassword = stored
            generated = MachineIdentity.generated(mac)
        }
        .task {
            // The push has landed (and is past the system slide): the figures may roll
            // only from here, so a reading arriving with the page never rolls under it.
            try? await Task.sleep(nanoseconds: 450_000_000)
            guard !Task.isCancelled else { return }
            settled = true
        }
        .onChange(of: mac.model) { _ in generated = MachineIdentity.generated(mac) }
        .onChange(of: mac.reportHostIdentity) { _ in generated = MachineIdentity.generated(mac) }
        .onDisappear {
            confirmTask?.cancel()
            save()
        }
        .fileMover(isPresented: $movingExport, file: machines.lastExport) { result in
            switch result {
            case .success: machines.lastExport = nil
            case .failure(let error): machines.lastError = error.localizedDescription
            }
        }
        .confirmationDialog(growPrompt, isPresented: showingGrow, titleVisibility: .visible, presenting: growTo) { gb in
            Button("Make it \(gb) GB") {
                machines.grow(mac, toGB: gb) { if let bigger = $0 { mac.diskBytes = bigger.diskBytes; grew = true } }
            }
        } message: { _ in
            Text("Everything on the Mac is kept, and it only takes space as macOS uses it. It can't be made smaller again, so make a backup first. The Mac must be shut down; a saved Mac (instant resume) is dropped.")
        }
        .confirmationDialog("Delete \(mac.name)?", isPresented: $confirmDelete, titleVisibility: .visible) {
            Button("Delete", role: .destructive) {
                machines.delete(mac.id)
                dismiss()
            }
        } message: {
            Text("Its disk is removed from this \(Device.name).")
        }
        .confirmationDialog("Clear Errors?", isPresented: $confirmClear, titleVisibility: .visible) {
            Button("Clear Errors") { machines.clearFailedBoots(mac) { cleared = $0 } }
        } message: {
            Text("Use this when this Mac won't start: after several failed boots (or a damaged installation) iBoot offers to reinstall macOS instead of booting it. It clears the failed-boot record in the Mac's NVRAM, so the next start boots macOS normally. Nothing else in its NVRAM changes (boot-args, the boot volume and the rest stay). Shut the Mac down first; a saved Mac (instant resume) is dropped.")
        }
    }

    /// One card each, rather than 170 lines in body: the single ViewBuilder expression was more than Swift 6's
    /// type checker would solve -- it gave up on this view at MacSettingsView.swift:124, naming a plain property
    /// read, which is the signature of a budget spent on the size of the expression. Each section below is now
    /// its own expression; the layout is unchanged (every section is a zero-spacing VStack, as the cards were).
    private var nameSection: some View {
        VStack(spacing: 0) {
            DeskHeading("Name", symbol: "tag")
            TextField("Name", text: $mac.name)
                .font(.system(size: 16))
                .submitLabel(.done)
                .padding(.horizontal, 17)
                .padding(.vertical, 14)
                .deskCard()
                .onSubmit(save)
        }
    }

    /// The Memory card.
    private var memorySection: some View {
        VStack(spacing: 0) {
            DeskHeading("Memory", symbol: "memorychip")
            VStack(alignment: .leading, spacing: 12) {
                HStack(alignment: .firstTextBaseline) {
                    Text("\(memoryGBShown) GB").font(.system(size: 26, weight: .bold))
                        .contentTransition(reduceMotion || !settled ? .identity : .numericText())
                        .animation(reduceMotion || !settled ? nil : DeskMotion.glide, value: memoryGBShown)
                    Spacer()
                    Text(Entitlements.increasedMemory ? "Outside the app's limit once JIT is on" : "Used from free storage if needed")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim).multilineTextAlignment(.trailing)
                }
                Stepper("Memory", value: memoryGB, in: Device.minimumRAMGB(forOS: mac.osName)...16)
                    .font(.system(size: 16))
                if let note = Device.memoryNote(memoryGBShown, osName: mac.osName) {
                    Text(note).font(.system(size: 13)).foregroundStyle(Desk.dim)
                }
            }
            .padding(17)
            .deskCard()
        }
    }

    /// The Processors card, laid out as the Memory card is: the count as the card's figure,
    /// the stepper on its own row, the note under it. The Stepper used to carry the count and
    /// the note as its label, which put its +/- beside two rows of text and the card's 10-point
    /// vertical padding made the whole thing cramped beside the other cards.
    private var processorsSection: some View {
        VStack(spacing: 0) {
            DeskHeading("Processors", symbol: "cpu")
            VStack(alignment: .leading, spacing: 12) {
                Text("\(cpus) CPUs").font(.system(size: 26, weight: .bold))
                    .contentTransition(reduceMotion || !settled ? .identity : .numericText())
                    .animation(reduceMotion || !settled ? nil : DeskMotion.glide, value: cpus)
                Stepper("Processors", value: $cpus, in: 1...6)
                    .font(.system(size: 16))
                Text("Extra CPUs help only work that keeps several cores busy.")
                    .font(.system(size: 13)).foregroundStyle(Desk.dim)
            }
            .padding(17)
            .deskCard()
        }
    }

    /// The About This Mac card: the model and the name it reports, and new serials for it.
    private var aboutSection: some View {
        VStack(spacing: 0) {
            DeskHeading("About This Mac", symbol: "laptopcomputer")
            VStack(alignment: .leading, spacing: 12) {
                Picker("Model", selection: identityChoice) {
                    Text(Self.deviceRow).tag(Self.deviceIdentity)
                    ForEach(MachineIdentity.models) { Text($0.label).tag($0.identifier) }
                }
                // Full width, like the Screen pickers beside it: a menu picker otherwise
                // stops at its label's width, shorter than every other control on the card.
                .pickerStyle(.menu)
                .frame(maxWidth: .infinity, alignment: .leading)
                .contentShape(Rectangle())
                Button("Generate New Serials", action: generateSerials)
                    .font(.system(size: 16, weight: .semibold)).foregroundStyle(Desk.accentLight)
                // The SMBIOS identity the guest reports, in this same card: each field shows what
                // the Mac will report (the value changed here, or the one its machine identifier
                // makes) and takes an edit, cut to the engine's own slot. Label above, the full
                // width text box below, with a hairline between rows; the buttons sit below.
                VStack(spacing: 0) {
                    identityField("Serial", mac.serial, generated.serial, limit: 12) { mac.serial = $0 }
                    divider
                    identityField("Board serial (MLB)", mac.boardSerial, generated.boardSerial, limit: 17) { mac.boardSerial = $0 }
                    divider
                    identityField("Model number", mac.modelNumber, generated.modelNumber, limit: 11) { mac.modelNumber = $0 }
                    divider
                    identityField("UUID", mac.uuid, generated.uuid, limit: 36) { mac.uuid = $0 }
                    divider
                    identityField("MAC address", mac.macAddress, generated.mac, limit: 17) { mac.macAddress = $0 }
                }
                Button("Revert to Generated") {
                    mac.serial = nil
                    mac.boardSerial = nil
                    mac.modelNumber = nil
                    mac.uuid = nil
                    mac.macAddress = nil
                    save()
                }
                .font(.system(size: 16, weight: .semibold)).foregroundStyle(Desk.accentLight)
            }
            .padding(17)
            .deskCard()
        }
    }

    /// One SMBIOS field of the About This Mac card: its label above, and the value the Mac
    /// reports (the change, or the generated value) in a full-width text box below, filled a
    /// little lighter than the card so it reads as a box without an outline. Edited into
    /// `change` and cut to the engine's slot `limit`, typed as the Mac reports it (upper case)
    /// and saved with the keyboard dismissed, as the Name field is.
    private func identityField(_ title: String, _ change: String?, _ generated: String, limit: Int,
                                _ set: @escaping (String?) -> Void) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            Text(title).font(.system(size: 15, weight: .semibold))
            TextField(title, text: Binding(get: { change ?? generated }, set: { text in
                let cut = String(text.prefix(limit)).uppercased()
                set(cut == generated ? nil : cut)
                save()
            }))
            .font(.system(size: 16)).autocorrectionDisabled().textInputAutocapitalization(.characters)
            .submitLabel(.done).onSubmit(save)
            .textFieldStyle(.plain)
            .padding(.horizontal, 12)
            .padding(.vertical, 10)
            .background(Desk.raised, in: RoundedRectangle(cornerRadius: 12, style: .continuous))
            .frame(maxWidth: .infinity)
        }
        .padding(.vertical, 8)
    }

    /// The Screen card.
    private var screenSection: some View {
        VStack(spacing: 0) {
            DeskHeading("Screen", symbol: "display")
            VStack(alignment: .leading, spacing: 12) {
                Picker("Shape", selection: aspectChoice) {
                    Text("This device").tag("device")
                    Text("16:9").tag("wide")
                }
                .pickerStyle(.segmented)
                Picker("Resolution", selection: resolutionChoice) {
                    Text("Default").tag("default")
                    Text("Retina").tag("retina")
                    Text("Performance").tag("performance")
                }
                .pickerStyle(.segmented)
                Text(screenSizeText)
                    .font(.system(size: 13)).foregroundStyle(Desk.dim)
                Toggle(isOn: displayIdentityOn) {
                    Text("Display identity").font(.system(size: 16))
                }
                Text(displayIdentityReport)
                    .font(.system(size: 13)).foregroundStyle(Desk.dim)
                Text(screenSummary)
                    .font(.system(size: 13)).foregroundStyle(Desk.dim)
            }
            .padding(17)
            .deskCard()
        }
    }

    /// The Biometrics card: the Mac's password, for the biometric unlock at its login screen.
    /// The password lives in this device's Keychain (GuestPassword), never in UserDefaults;
    /// the toggle only remembers that the feature is on. Saved with Confirm under the field
    /// (or submit, Done) — the note follows the stored password, so it changes only when
    /// confirmed, never as the field is typed in.
    private var unlockSection: some View {
        VStack(spacing: 0) {
            DeskHeading("Biometrics", symbol: Device.biometrySymbol)
            VStack(alignment: .leading, spacing: 12) {
                Toggle(isOn: $biometricUnlock) {
                    Text("Unlock with Face ID or Touch ID").font(.system(size: 16))
                }
                SecureField("The Mac's password", text: $guestPassword)
                    .font(.system(size: 16))
                    .submitLabel(.done)
                    // The card's other text fields end with the MAC address, which iOS
                    // Password AutoFill takes for this field's username: it then pairs the
                    // two, offers to fill/save a login, and can put the MAC (the ROM) into
                    // the password field, which Done then stores in the Keychain. This
                    // password is Henge's own Keychain item, not an iCloud Keychain login,
                    // so keep Password AutoFill (and its strong-password fill) out of it.
                    .textContentType(.oneTimeCode)
                    .onSubmit { confirmPassword() }
                // The confirm below the field itself: a tap stores what is typed now, so
                // saving does not rest on the keyboard's Done alone. The checkmark beside
                // it acknowledges the save for a moment.
                HStack(spacing: 8) {
                    Button("Confirm") { confirmPassword() }
                        .font(.system(size: 16, weight: .semibold)).foregroundStyle(Desk.accentLight)
                    if confirmShown {
                        Image(systemName: "checkmark.circle.fill")
                            .font(.system(size: 16, weight: .semibold))
                            .foregroundStyle(Desk.good)
                            .transition(.scale(scale: 0.6).combined(with: .opacity))
                            .accessibilityLabel("Saved")
                    }
                }
                Text(savedPassword.isEmpty
                     ? "When macOS reaches its login screen, Henge asks for Face ID or Touch ID and types this password in for you. It stays in this \(Device.name)'s Keychain and goes nowhere else. Type it and tap Confirm to store it; clear the field and tap Confirm to remove it. Symbols follow the keyboard layout chosen in Settings › Keyboard."
                     : "Saved. It is typed when the Mac shows its login screen, after Face ID or Touch ID. It is also typed when the Mac locks later, which unlocks it the same way.")
                    .font(.system(size: 13)).foregroundStyle(Desk.dim)
            }
            .padding(17)
            .deskCard()
        }
    }

    /// Stores what the field holds in the Keychain (or removes it when empty), updates the
    /// section's saved state, and shows the checkmark for a moment so the tap is answered.
    private func confirmPassword() {
        GuestPassword.save(guestPassword, for: mac.id)
        savedPassword = guestPassword
        confirmTask?.cancel()
        withAnimation(reduceMotion ? nil : DeskMotion.panel) { confirmShown = true }
        confirmTask = Task { @MainActor in
            try? await Task.sleep(for: .seconds(1.5))
            guard !Task.isCancelled else { return }
            withAnimation(reduceMotion ? nil : DeskMotion.panel) { confirmShown = false }
        }
    }

    /// The Storage card.
    private var storageSection: some View {
        VStack(spacing: 0) {
            DeskHeading("Storage", symbol: "internaldrive")
            VStack(spacing: 11) {
                HStack {
                    Text("\(ByteText.floored(machines.bytesUsed(for: mac))) used").font(.system(size: 16))
                    Spacer()
                    Text("of \(ByteText.floored(mac.diskBytes))").font(.system(size: 16)).foregroundStyle(Desk.dim)
                }
                DeskBar(fraction: diskUsedFraction)
                if machines.growing != nil {
                    Text("Making the disk bigger… keep Henge open").font(.system(size: 15)).frame(maxWidth: .infinity, alignment: .leading)
                } else if !Machines.biggerDisks(than: mac.diskBytes).isEmpty {
                    // No isLinux guard: it came in with Tomba247's disk work (a8e89b3), where VirtualMac has one for
                    // Linux guests. This tree has no Linux guests -- osName is always a macOS release name (Installer
                    // sets it from the release) -- so the guard was vacuously true and its member does not exist here.
                    Menu {
                        ForEach(Machines.biggerDisks(than: mac.diskBytes), id: \.self) { gb in Button("\(gb) GB") { growTo = gb } }
                    } label: {
                        HStack {
                            Text("Make Disk Bigger…").font(.system(size: 16)).foregroundStyle(Desk.accentLight)
                            Spacer()
                        }
                    }
                    .disabled(machines.exporting != nil)
                }
                if grew {
                    Text("Now start the Mac, open Terminal and run this, so macOS uses the new space:\n\ndiskutil apfs resizeContainer disk0s2 0")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim).textSelection(.enabled)
                        .frame(maxWidth: .infinity, alignment: .leading)
                }
            }
            .padding(17)
            .deskCard()
        }
    }

    private var manage: some View {
        VStack(spacing: 0) {
            if let error = machines.lastError {
                Text(error).font(.system(size: 14)).foregroundStyle(Desk.bad).padding(17).frame(maxWidth: .infinity, alignment: .leading)
                divider
            }
            if let name = machines.exporting {
                VStack(alignment: .leading, spacing: 9) {
                    Text(machines.checking ? "Checking \(name)'s backup… keep Henge open" : "Backing up \(name)… keep Henge open").font(.system(size: 15))
                    DeskBar(fraction: machines.exported)
                }
                .padding(17)
            } else {
                row("Back Up", symbol: "square.and.arrow.up", tint: Desk.accentLight) { machines.export(mac) }
            }
            if let folder = machines.lastExport {
                VStack(alignment: .leading, spacing: 8) {
                    Text("\(ByteText.floored(machines.lastExportBytes)), compressed and checked. To restore it, choose Bring in a Mac and pick this folder. Saved in Files, under Henge, Exports, \(folder.lastPathComponent). Deleting Henge deletes it too, so move it somewhere else first.")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                    Button("Move Out of Henge…") { movingExport = true }
                        .font(.system(size: 15, weight: .semibold)).foregroundStyle(Desk.accentLight)
                }
                .padding(17)
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            divider
            row("Clear Errors", symbol: nil, tint: Desk.accentLight) { confirmClear = true }
            if cleared {
                Text("Cleared. The next time this Mac starts, iBoot boots macOS instead of offering to reinstall it.")
                    .font(.system(size: 13)).foregroundStyle(Desk.dim)
                    .padding(17).frame(maxWidth: .infinity, alignment: .leading)
            }
            divider
            row("Delete this Mac", symbol: nil, tint: Desk.bad) { confirmDelete = true }
        }
        .deskCard()
    }

    private var divider: some View { Rectangle().fill(Desk.hairline).frame(height: 0.5) }

    private func row(_ title: String, symbol: String?, tint: Color, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack {
                Text(title).font(.system(size: 16)).foregroundStyle(tint)
                Spacer()
                if let symbol { Image(systemName: symbol).foregroundStyle(tint) }
            }
            .padding(.horizontal, 17)
            .padding(.vertical, 14)
            .contentShape(Rectangle())
        }
    }

    /// How much of the disk is in use, for the bar under the Storage heading. Same reason as ByteText.floored above:
    /// the inline Double(max(mac.diskBytes, 1)) spelling is another expression the type checker works through in the view.
    /// max(mac.diskBytes, 1) and the condition below agree on every Int64, negative sizes included.
    private var diskUsedFraction: Double {
        Double(machines.bytesUsed(for: mac)) / Double(mac.diskBytes > 0 ? mac.diskBytes : 1)
    }

    /// The memory figure and the Memory stepper's value, in GB. The stepper takes an explicitly typed Binding, for the
    /// same reason as aspectChoice: get/set closures passed inline make the whole call one big inference.
    private var memoryGBShown: Int { max(mac.ramMB / 1024, Device.minimumRAMGB(forOS: mac.osName)) }
    private var memoryGB: Binding<Int> {
        let least = Device.minimumRAMGB(forOS: mac.osName)
        return Binding(get: { max(mac.ramMB / 1024, least) }, set: { mac.ramMB = $0 * 1024; save() })
    }

    /// The display identity switch, with its side effect: on for a Mac
    /// that never chose (nil), off only when this Mac turned it off. Save on every change.
    private var displayIdentityOn: Binding<Bool> {
        Binding(get: { mac.displayIdentity ?? true }, set: { mac.displayIdentity = $0; save() })
    }

    /// The line under the display identity switch: what it writes, and what it is for.
    /// Hoisted for the same type-checker reason as screenSummary.
    private var displayIdentityReport: String {
        "Writes the notched panel's /product flags where this Mac's tree already carries them, for the taller menu bar and Dynamic Island."
    }

    /// The disk-size dialog's title and its flag. Both hoisted: an interpolation with a nil-coalesce plus an inline
    /// Binding, passed among confirmationDialog's overloads and two trailing closures, is the same shape that timed the
    /// type checker out at line 136, and it is the last such expression left in this view.
    private var growPrompt: String { "Make the disk \(growTo ?? 0) GB?" }
    private var showingGrow: Binding<Bool> {
        Binding(get: { growTo != nil }, set: { if !$0 { growTo = nil } })
    }

    /// The resolution's size, under the resolution picker. Hoisted for the same reason as
    /// screenSummary.
    private var screenSizeText: String {
        "\(mac.screen.width) × \(mac.screen.height)"
    }

    /// The paragraph under the Screen card's toggles: what Retina and Performance cost,
    /// and when the change takes effect. Hoisted for the same reason as displayIdentityReport: as one
    /// expression with a ternary inside its interpolation it outran Swift 6's type checker at MacSettingsView.swift:131.
    private var screenSummary: String {
        return "Retina is sharper and slower. Performance draws about 30% fewer pixels. Applies the next time this Mac starts."
    }

    /// The identity picker's tag for the device Henge runs on, where the "Report this iPad" toggle
    /// used to be.
    private static let deviceIdentity = "device"

    /// The picker's first row, with the chip the device has when the identity table knows it —
    /// without its make, as the model rows read — so every row of the list names its machine's
    /// chip the same way, model or device.
    private static var deviceRow: String {
        guard let chip = Device.chipName else { return "This \(Device.name)" }
        let short = chip.hasPrefix("Apple ") ? String(chip.dropFirst("Apple ".count)) : chip
        return "This \(Device.name) (\(short))"
    }

    /// The identity picker: the device Henge runs on, or one of the models in MachineIdentity. A Mac with
    /// no model chosen reports the device's own identity, as the picker's first entry says.
    private var identityChoice: Binding<String> {
        Binding(get: {
            if mac.reportHostIdentity == true { return Self.deviceIdentity }
            return mac.model ?? Self.deviceIdentity
        }, set: { choice in
            mac.reportHostIdentity = choice == Self.deviceIdentity
            mac.model = choice == Self.deviceIdentity ? nil : choice
            save()
        })
    }

    /// The two Screen pickers' selections, as explicitly typed Binding<String>. Built inline, their
    /// get/set closures cost Swift 6's type checker more than it will spend inferring Binding's Value
    /// through a Picker (MacSettingsView.swift:136, "unable to type-check this expression in
    /// reasonable time").
    private var aspectChoice: Binding<String> { Binding(get: { selectedAspect }, set: setAspect) }
    private var resolutionChoice: Binding<String> { Binding(get: { selectedResolution }, set: setResolution) }

    /// Which shape segment the Mac's screen is on: the value side of aspectChoice. The three
    /// performance sizes have a width of their own (1600), so the size tells shape and resolution
    /// apart without another stored field.
    private var selectedAspect: String {
        if mac.retinaWide == true { return "wide" }
        if mac.screen.width == 1920, mac.screen.height == 1080 { return "wide" }
        if mac.screen.width == Device.performanceWidescreen.width,
           mac.screen.height == Device.performanceWidescreen.height { return "wide" }
        return "device"
    }

    /// Which resolution segment the Mac's screen is on: the value side of resolutionChoice.
    private var selectedResolution: String {
        if mac.retinaWide == true { return "retina" }
        if mac.isRetina { return "retina" }
        if mac.screen.width == Device.performanceScreen.width,
           mac.screen.height == Device.performanceScreen.height { return "performance" }
        if mac.screen.width == Device.performanceWidescreen.width,
           mac.screen.height == Device.performanceWidescreen.height { return "performance" }
        return "default"
    }

    /// Choosing a shape keeps the resolution; choosing a resolution keeps the shape.
    private func setAspect(_ aspect: String) {
        setScreen(aspect: aspect, resolution: selectedResolution)
    }

    private func setResolution(_ resolution: String) {
        setScreen(aspect: selectedAspect, resolution: resolution)
    }

    /// What choosing shape and resolution writes: the retina flags, then the size that pair names.
    /// Retina is the panel's own pixels at this device's shape, or 3840 × 2160 at 16:9.
    private func setScreen(aspect: String, resolution: String) {
        mac.retinaWide = aspect == "wide" && resolution == "retina"
        mac.retina = aspect == "device" && resolution == "retina"
        switch (aspect, resolution) {
        case ("wide", "default"): (mac.screenWidth, mac.screenHeight) = (1920, 1080)
        case ("wide", "performance"): (mac.screenWidth, mac.screenHeight) = Device.performanceWidescreen
        case ("device", "performance"): (mac.screenWidth, mac.screenHeight) = Device.performanceScreen
        default: (mac.screenWidth, mac.screenHeight) = Device.fittingScreen
        }
        save()
    }

    private func save() {
        if mac.name.isEmpty { mac.name = "Mac" }
        guard machines.all.contains(where: { $0.id == mac.id }) else { return }
        machines.update(mac)
    }

    private func generateSerials() {
        let seed: UInt64 = UInt64.random(in: 1 ..< UInt64.max)
        let g = MachineIdentity.fresh(mac, seed: seed)
        mac.serial = g.serial
        mac.boardSerial = g.boardSerial
        mac.modelNumber = g.modelNumber
        mac.uuid = g.uuid
        mac.macAddress = g.mac
        save()
        HengeLog.log("machines", "new identity for \(mac.name), model \(mac.model ?? "from the device")")
    }
}
