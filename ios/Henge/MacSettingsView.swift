import SwiftUI

/// One Mac: what it has, and what can be done with it.
struct MacSettingsView: View {
    @ObservedObject private var machines = Machines.shared
    @Environment(\.dismiss) private var dismiss
    @State private var mac: VirtualMac
    @State private var confirmDelete = false
    @State private var confirmResetIdentity = false
    @State private var movingExport = false
    // 3, not 4: with the Mac at 5 CPUs every CPU thread ran only 33% of the interval on an M4
    // iPad (henge.log, 2026-11-30: `cpu thread ran 33%`, kick all 795/s, TLBI posts 1.5K/s), and
    // 3 was markedly quicker in use.  The host keeps a core for translating and drawing.
    @AppStorage("henge.cpus") private var cpus = 3
    @State private var audioToolMessage: String?
    @State private var growTo: Int?
    @State private var grew = false
    init(mac: VirtualMac) { _mac = State(initialValue: mac) }

    var body: some View {
        ScrollView {
            VStack(spacing: 0) {
                nameSection
                memorySection
                processorsSection
                soundSection
                aboutSection
                screenSection
                storageSection
                DeskHeading("Manage")
                manage
            }
            .padding(.horizontal, 16)
            .padding(.bottom, 24)
            .deskColumn()
        }
        .background(Desk.page)
        .navigationTitle(mac.name)
        .navigationBarTitleDisplayMode(.inline)
        .onDisappear(perform: save)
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
        .confirmationDialog("Reset \(mac.name)'s identity?", isPresented: $confirmResetIdentity, titleVisibility: .visible) {
            Button("Reset", role: .destructive) { resetIdentity() }
        } message: {
            Text("A new model, serial, board serial, UUID and ROM are derived from a fresh machine identifier, and the serial and model chosen above are cleared. The Mac must be shut down first. macOS keeps its own copy of the identity it was installed with, so a reinstalled Mac is unaffected; this only changes what Henge reports at boot.")
        }
    }

    /// One card each, rather than 170 lines in body: the single ViewBuilder expression was more than Swift 6's
    /// type checker would solve -- it gave up on this view at MacSettingsView.swift:124, naming a plain property
    /// read, which is the signature of a budget spent on the size of the expression. Each section below is now
    /// its own expression; the layout is unchanged (every section is a zero-spacing VStack, as the cards were).
    private var nameSection: some View {
        VStack(spacing: 0) {
            DeskHeading("Name")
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
            DeskHeading("Memory")
            VStack(alignment: .leading, spacing: 12) {
                HStack(alignment: .firstTextBaseline) {
                    Text("\(memoryGBShown) GB").font(.system(size: 26, weight: .bold))
                    Spacer()
                    Text(Entitlements.increasedMemory ? "Outside the app's limit once JIT is on" : "Used from free storage if needed")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim).multilineTextAlignment(.trailing)
                }
                Stepper("Memory", value: memoryGB, in: Device.memoryChoices)
                    .font(.system(size: 16))
                if let note = Device.memoryNote(memoryGBShown) {
                    Text(note).font(.system(size: 13)).foregroundStyle(Desk.dim)
                }
            }
            .padding(17)
            .deskCard()
        }
    }

    /// The Processors card.
    private var processorsSection: some View {
        VStack(spacing: 0) {
            DeskHeading("Processors")
            Stepper(value: $cpus, in: 1...6) {
                HStack {
                    Text("CPUs").font(.system(size: 16))
                    Spacer()
                    Text("\(cpus)").font(.system(size: 16, weight: .semibold))
                }
            }
            .padding(.horizontal, 17)
            .padding(.vertical, 10)
            .deskCard()
            Text("3 is the quickest on an iPad: a fourth and fifth CPU thread each leave their translated code for the host a thousand times a second and mostly take time from the cores that translate and draw. More CPUs only help work that keeps several cores busy at once.")
                .font(.system(size: 13)).foregroundStyle(Desk.dim)
        }
    }

    /// The Sound card.
    private var soundSection: some View {
        VStack(spacing: 0) {
            DeskHeading("Sound")
            VStack(alignment: .leading, spacing: 12) {
                Toggle(isOn: soundOn) {
                    Text("Mac audio output").font(.system(size: 16))
                }
                Text("Turn this off to save power when you don’t need sound. Changes take effect after you shut down macOS and start it again.")
                    .font(.system(size: 13)).foregroundStyle(Desk.dim)
                if let tool = Bundle.main.url(forResource: "guest-audio-routing", withExtension: "sh") {
                    DisclosureGroup("Keep sound on in Sequoia") {
                        VStack(alignment: .leading, spacing: 10) {
                            Text("Leave Mac audio output on. In the running Mac, open Terminal and choose Details → Sequoia audio to type the power saving or restore command. To run the tool from the shared folder instead, copy it below.")
                            Button("Copy audio tool to Shared") { copyAudioTool(tool) }
                            if let audioToolMessage {
                                Text(audioToolMessage)
                            }
                            Text("With Henge file sharing set up, run this in the virtual Mac’s Terminal and restart macOS.")
                            Text("sudo /bin/sh ~/Henge/guest-audio-routing.sh apply")
                                .font(.system(.caption, design: .monospaced))
                                .textSelection(.enabled)
                            Text("To undo, run the same command with restore in place of apply and restart.")
                        }
                        .padding(.top, 8)
                        .font(.footnote)
                    }
                    .font(.system(size: 15))
                }
            }
            .padding(17)
            .deskCard()
        }
    }

    /// The About This Mac card: what the Mac says it is, and the serial and model it says it with.
    /// The identity choices sit here, as one picker: the device Henge runs on, the model its machine
    /// identifier makes, or one of the models in MachineIdentity. macOS keeps the identity it was
    /// installed with, so they are chosen before the first start.
    private var aboutSection: some View {
        VStack(spacing: 0) {
            DeskHeading("About This Mac")
            VStack(alignment: .leading, spacing: 12) {
                Picker("Identity", selection: identityChoice) {
                    Text("From the machine identifier").tag("")
                    Text("This device").tag(Self.deviceIdentity)
                    ForEach(MachineIdentity.models) { Text($0.label).tag($0.identifier) }
                }
                TextField("Serial", text: serialText)
                    .font(.system(size: 16, design: .monospaced))
                    .textInputAutocapitalization(.characters)
                    .autocorrectionDisabled()
                    .submitLabel(.done)
                    .onSubmit(save)
                if mac.reportHostIdentity == true {
                    Toggle(isOn: reportsHostModelID) {
                        Text("Also report a model identifier").font(.system(size: 16))
                    }
                    Text(modelReport)
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                }
                Text(identitySummary)
                    .font(.system(size: 13)).foregroundStyle(identityProblem == nil ? Desk.dim : Desk.bad)
            }
            .padding(17)
            .deskCard()
        }
    }

    /// The Screen card.
    private var screenSection: some View {
        VStack(spacing: 0) {
            DeskHeading("Screen")
            VStack(alignment: .leading, spacing: 12) {
                Picker("Shape", selection: aspectChoice) {
                    Text("This device").tag("device")
                    Text("16:9").tag("wide")
                }
                .pickerStyle(.segmented)
                Picker("Resolution", selection: resolutionChoice) {
                    Text("Default").tag("default")
                    if Device.isPad || selectedAspect == "wide" {
                        Text("Retina").tag("retina")
                    }
                    Text("Performance").tag("performance")
                }
                .pickerStyle(.segmented)
                Text(screenSummary)
                    .font(.system(size: 13)).foregroundStyle(Desk.dim)
            }
            .padding(17)
            .deskCard()
        }
    }

    /// The Storage card.
    private var storageSection: some View {
        VStack(spacing: 0) {
            DeskHeading("Storage")
            VStack(spacing: 11) {
                HStack {
                    Text("\(ByteText.floored(mac.bytesUsed)) used").font(.system(size: 16))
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

    private func copyAudioTool(_ tool: URL) {
        let fm = FileManager.default
        let destination = Sharing.folder.appendingPathComponent(tool.lastPathComponent)
        do {
            try fm.createDirectory(at: Sharing.folder, withIntermediateDirectories: true)
            do {
                try fm.copyItem(at: tool, to: destination)
            } catch CocoaError.fileWriteFileExists {
                guard fm.contentsEqual(atPath: tool.path, andPath: destination.path) else {
                    audioToolMessage = "A different file named guest-audio-routing.sh is in Shared. Rename it in Files, then copy the tool again."
                    return
                }
            }
            audioToolMessage = "Audio tool is ready in Shared."
        } catch {
            audioToolMessage = "Couldn’t copy the audio tool. \(error.localizedDescription)"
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
                divider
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
            row("Reset Machine Identity", symbol: "arrow.counterclockwise", tint: Desk.accentLight) { confirmResetIdentity = true }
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
        Double(mac.bytesUsed) / Double(mac.diskBytes > 0 ? mac.diskBytes : 1)
    }

    /// The memory figure and the Memory stepper's value, in GB. The stepper takes an explicitly typed Binding, for the
    /// same reason as aspectChoice: get/set closures passed inline make the whole call one big inference.
    private var memoryGBShown: Int { mac.ramMB / 1024 }
    private var memoryGB: Binding<Int> {
        Binding(get: { mac.ramMB / 1024 }, set: { mac.ramMB = $0 * 1024; save() })
    }

    /// The two toggles in this view, each with its side effects. Inline, a get/set pair on a Toggle is another
    /// expression whose type the compiler has to work out around the label closure.
    private var soundOn: Binding<Bool> {
        Binding(get: { mac.soundEnabled ?? true }, set: {
            mac.soundEnabled = $0
            save()
        })
    }
    private var reportsHostModelID: Binding<Bool> {
        Binding(get: { mac.reportHostModelID ?? false }, set: { mac.reportHostModelID = $0; save() })
    }

    /// The line under the model-identifier toggle: three interpolations, one of them a call, in one Text. Hoisted for
    /// the reason given on screenSummary.
    private var modelReport: String {
        "Reports \(Device.snappedModelIdentifier(forOS: mac.osName)) so this Mac shows a matching icon; the name stays \(Device.marketingName). Snaps to the newest \(Device.name) this macOS recognises. Experimental: macOS keys some hardware decisions off the model."
    }

    /// The disk-size dialog's title and its flag. Both hoisted: an interpolation with a nil-coalesce plus an inline
    /// Binding, passed among confirmationDialog's overloads and two trailing closures, is the same shape that timed the
    /// type checker out at line 136, and it is the last such expression left in this view.
    private var growPrompt: String { "Make the disk \(growTo ?? 0) GB?" }
    private var showingGrow: Binding<Bool> {
        Binding(get: { growTo != nil }, set: { if !$0 { growTo = nil } })
    }

    /// The paragraph under the Screen pickers: the size they make, what Retina and Performance cost,
    /// and when the change takes effect. Hoisted for the same reason as identitySummary: as one
    /// expression with a ternary inside its interpolation it outran Swift 6's type checker at MacSettingsView.swift:131.
    private var screenSummary: String {
        let retina = Device.isPad || selectedAspect == "wide" ? "Retina draws each pixel twice, at half the desktop size: sharper and slower. " : ""
        return "\(mac.screen.width) × \(mac.screen.height). This \(Device.name) keeps the shape macOS fills without bars; 16:9 is the classic widescreen shape. \(retina)Performance renders about 30% fewer pixels, for speed. Changes apply the next time this Mac starts."
    }

    /// The serial is saved as typed and checked by identityProblem.
    private var serialText: Binding<String> {
        Binding(get: { mac.serial ?? "" }, set: { mac.serial = $0.isEmpty ? nil : $0 })
    }

    /// The identity picker's tag for the device Henge runs on, where the "Report this iPad" toggle
    /// used to be.
    private static let deviceIdentity = "device"

    /// The identity picker: its empty tag is "no choice" (the machine identifier's own model), the
    /// device tag turns on reportHostIdentity, and anything else is a model identifier.
    private var identityChoice: Binding<String> {
        Binding(get: {
            if mac.reportHostIdentity == true { return Self.deviceIdentity }
            return mac.model ?? ""
        }, set: { choice in
            mac.reportHostIdentity = choice == Self.deviceIdentity
            if choice != Self.deviceIdentity { mac.reportHostModelID = false }
            mac.model = (choice.isEmpty || choice == Self.deviceIdentity) ? nil : choice
            save()
        })
    }

    /// The two Screen pickers' selections, as explicitly typed Binding<String>. Built inline, their
    /// get/set closures cost Swift 6's type checker more than it will spend inferring Binding's Value
    /// through a Picker (MacSettingsView.swift:136, "unable to type-check this expression in
    /// reasonable time").
    private var aspectChoice: Binding<String> { Binding(get: { selectedAspect }, set: setAspect) }
    private var resolutionChoice: Binding<String> { Binding(get: { selectedResolution }, set: setResolution) }
    private var identityProblem: String? { MachineIdentity.problem(mac.serial ?? "") }
    /// What the card says: the serial's problem if it has one, else what the identity choices do.
    /// Hoisted like the other summaries here: it is read twice, and a computed Text with a ternary
    /// inside is what timed the type checker out before.
    private var identitySummary: String {
        if let problem = identityProblem { return problem }
        return "\"This device\" makes About This Mac report the \(Device.name) Henge runs on, its name and chip, as \"Report this \(Device.name)\" did. \"From the machine identifier\" reports the model that identifier makes; any other choice reports that model and the serial below. macOS keeps the identity it was installed with, so choose them before the first start; changing them later does not move an installed macOS to the new Mac. macOS 15.6.1, 26.6.2 and 27.2 guests also report a software machine to the account, activation and cloud services, whatever these fields say, so iCloud and the App Store work."
    }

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

    /// Choosing a shape keeps the resolution; choosing a resolution keeps the shape. A resolution
    /// this device cannot show at its own shape (Retina on an iPhone) falls back to Default.
    private func setAspect(_ aspect: String) {
        var resolution = selectedResolution
        if aspect == "device", resolution == "retina", !Device.isPad { resolution = "default" }
        setScreen(aspect: aspect, resolution: resolution)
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

    private func resetIdentity() {
        guard [0, 2].contains(henge_vm_state()) else { mac.name = mac.name; machines.lastError = "Shut the Mac down first."; return }
        InstantResume.discard(for: mac)
        mac.ecid = UInt64.random(in: 1 << 40 ..< 1 << 62)
        mac.seed = 0
        mac.serial = nil
        mac.model = nil
        save()
        HengeLog.log("machines", "reset identity for \(mac.name): new ECID \(mac.ecid)")
    }
}
