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

    var body: some View {
        Form {
            ForEach(EngineTuning.knobSections) { section in
                Section {
                    ForEach(section.knobs) { knob in
                        KnobSwitch(knob: knob).id("\(reload)-\(knob.name)")
                    }
                    ForEach(section.choices) { choice in
                        KnobChoice(choice: choice).id("\(reload)-\(choice.name)")
                    }
                } header: {
                    Text(section.title)
                }
            }
            Section {
                Button("Back to the engine's defaults", role: .destructive) {
                    EngineTuning.resetKnobs()
                    reload += 1
                }
            } footer: {
                Text("A Mac reads these when it starts, so start it again to apply them. Documents/henge-env.txt, when it exists, overrides them. The refresh rate, superblocks, grouped accesses, idle spin and disk flush are on Performance; HV_JIT_SEGMENTS takes a count rather than on or off, and the HV_K1-K3 switches are experiment hooks: those stay in the file.")
            }
        }
        .navigationTitle("Engine settings")
        .navigationBarTitleDisplayMode(.inline)
    }
}

/// One knob: its own state so the switch moves the moment it is tapped, written through to
/// UserDefaults and the environment.
private struct KnobSwitch: View {
    let knob: EngineTuning.Knob
    @State private var on: Bool

    init(knob: EngineTuning.Knob) {
        self.knob = knob
        _on = State(initialValue: EngineTuning.knobState(knob))
    }

    var body: some View {
        Toggle(isOn: $on) {
            VStack(alignment: .leading, spacing: 4) {
                Text(knob.title)
                Text(knob.name)
                    .font(.caption2)
                    .monospaced()
                    .fontWeight(.medium)
                    .foregroundStyle(.secondary)
                Text(knob.detail)
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
        }
        .onChange(of: on) { value in
            EngineTuning.setKnob(knob, on: value)
        }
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
                Text(choice.title)
                Text(choice.name)
                    .font(.caption2)
                    .monospaced()
                    .fontWeight(.medium)
                    .foregroundStyle(.secondary)
                Text(choice.detail)
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
            Spacer()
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
    }
}
