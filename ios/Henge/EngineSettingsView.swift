import SwiftUI

/// Settings > Performance > Engine settings: every engine knob as a switch, where
/// Documents/henge-env.txt cannot be written without a Mac. Each switch is one variable from the
/// engine's own table (core/machine.c), with the value it takes when on and the one it takes when
/// off, so nothing here is a number to remember or a name to spell. `EngineTuning.apply` writes
/// them before every Mac start; the file still wins when it exists, so a setting here never fights
/// one copied over from a build machine.
struct EngineSettingsView: View {
    /// Bumped by the reset button: the switches keep their own copies of the stored choice, so a
    /// new id is how they read it again.
    @State private var reload = 0
    /// Whether the page's own title has pinned, read from its folded report: the page's
    /// top edge and pinned title are an overlay beside the scroll view, which no
    /// preference reaches, so the page passes the pin down itself.
    @State private var titlePinned = false

    var body: some View {
        ScrollView {
            VStack(spacing: 0) {
                DeskSubtitle("Engine settings", key: "engine", reportKey: "engine-settings")
                ForEach(EngineTuning.knobSections) { section in
                    DeskHeading(section.title, symbol: section.symbol)
                    VStack(spacing: 0) {
                        ForEach(Array(section.knobs.enumerated()), id: \.element.name) { index, knob in
                            if index > 0 { SettingsDivider() }
                            KnobSwitch(knob: knob).id("\(reload)-\(knob.name)")
                        }
                        if !section.knobs.isEmpty && !section.choices.isEmpty { SettingsDivider() }
                        ForEach(Array(section.choices.enumerated()), id: \.element.name) { index, choice in
                            if index > 0 { SettingsDivider() }
                            KnobChoice(choice: choice).id("\(reload)-\(choice.name)")
                        }
                    }
                    .deskCard()
                }
                DeskHeading("Reset", symbol: "arrow.counterclockwise")
                VStack(spacing: 0) {
                    Button("Back to the engine's defaults", role: .destructive) {
                        EngineTuning.resetKnobs()
                        reload += 1
                    }
                    .font(.system(size: 16, weight: .semibold))
                    .foregroundStyle(Desk.bad)
                    .settingsRow()
                    SettingsNote("A Mac reads these when it starts, so start it again to apply them. Documents/henge-env.txt, when it exists, overrides them. The refresh rate, superblocks, grouped accesses, idle spin and disk flush are on Performance; HV_JIT_SEGMENTS takes a count rather than on or off, and the HV_K1-K3 switches are experiment hooks: those stay in the file.")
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
        .overlay(alignment: .top) { DeskPageEdge(title: "Engine settings", pinned: titlePinned) }
        .deskClearBar()
        .onPreferenceChange(DeskPageTitleKey.self) { info in
            titlePinned = (info["engine-settings"]?.offset ?? 0) >= Desk.titleCollapse * Desk.titlePinFraction
        }
    }
}

/// One knob: its own state so the switch moves the moment it is tapped, written through to
/// UserDefaults and the environment. The row is the settings pages' own style: title, the
/// variable's name in small type, and what it does under it.
private struct KnobSwitch: View {
    let knob: EngineTuning.Knob
    @State private var on: Bool

    init(knob: EngineTuning.Knob) {
        self.knob = knob
        _on = State(initialValue: EngineTuning.knobState(knob))
    }

    var body: some View {
        HStack(alignment: .center, spacing: 8) {
            VStack(alignment: .leading, spacing: 4) {
                Text(knob.title).font(.system(size: 16)).foregroundStyle(Desk.text)
                Text(knob.name)
                    .font(.system(size: 11, design: .monospaced).weight(.medium))
                    .foregroundStyle(Desk.faint)
                Text(knob.detail)
                    .font(.system(size: 13))
                    .foregroundStyle(Desk.dim)
            }
            Spacer(minLength: 12)
            if on != knob.defaultOn {
                UndoButton(label: "Reset \(knob.title) to its default") { on = knob.defaultOn }
            }
            // Hidden label: the row title already names it, and a switch's own label said it a second time.
            Toggle("", isOn: $on)
                .labelsHidden()
                .accessibilityLabel(knob.title)
        }
        .onChange(of: on) { value in
            EngineTuning.setKnob(knob, on: value)
        }
        .settingsRow()
    }
}

/// One size knob: a picker over the values the engine accepts, written through to UserDefaults and
/// the environment like a switch.
private struct KnobChoice: View {
    let choice: EngineTuning.Choice
    @State private var value: String

    init(choice: EngineTuning.Choice) {
        self.choice = choice
        _value = State(initialValue: EngineTuning.choiceState(choice))
    }

    var body: some View {
        HStack(alignment: .center) {
            VStack(alignment: .leading, spacing: 4) {
                Text(choice.title).font(.system(size: 16)).foregroundStyle(Desk.text)
                Text(choice.name)
                    .font(.system(size: 11, design: .monospaced).weight(.medium))
                    .foregroundStyle(Desk.faint)
                Text(choice.detail)
                    .font(.system(size: 13))
                    .foregroundStyle(Desk.dim)
            }
            Spacer(minLength: 12)
            if value != choice.defaultValue {
                UndoButton(label: "Reset \(choice.title) to its default") { value = choice.defaultValue }
            }
            // Hidden label: the row title already names it, and a menu picker's own label said it a second time.
            Picker("", selection: $value) {
                ForEach(choice.options) { option in
                    Text(option.label).tag(option.value)
                }
            }
            .pickerStyle(.menu)
            .labelsHidden()
        }
        .onChange(of: value) { newValue in
            EngineTuning.setChoice(choice, value: newValue)
        }
        .settingsRow()
    }
}

/// The undo beside a knob that is not at its default: a button back to the engine's default
/// for that one knob, as the Reset card does for every knob at once.
private struct UndoButton: View {
    let label: String
    let action: () -> Void

    var body: some View {
        Button(action: action) {
            Image(systemName: "arrow.uturn.backward")
                .font(.system(size: 15, weight: .medium))
                .foregroundStyle(Desk.accentLight)
                .frame(width: 36, height: 44)
                .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .accessibilityLabel(label)
    }
}
