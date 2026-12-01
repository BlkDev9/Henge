import SwiftUI

/// Settings > Performance > Engine settings: the engine variables typed on the device, where
/// Documents/henge-env.txt cannot be written without a Mac. KEY=VALUE per line, the same text the
/// file holds, and `EngineTuning.apply` reads it before every Mac start. The file still wins when
/// it exists, so a setting here never fights one copied over from a build machine.
struct EngineSettingsView: View {
    @AppStorage(EngineTuning.extraKey) private var text = ""

    /// Kept out of the field itself: a comment block nobody asked for is harder to edit than a
    /// button that inserts it, and the field stays empty until it is wanted.
    private static let examples = """
    # One KEY=VALUE per line, as in Documents/henge-env.txt. Applied the next time a Mac starts.
    # HV_RECHECK=0    drop the exact page-end check: ~13% less code per block, more helper calls
    # HV_QOS=ui       the Mac's CPU threads at user-interactive priority
    # HV_STATS=2      a stats block every 2 s in the log (0 turns them off)
    # HV_GROUPS=1     group memory accesses (bigger code, measured no faster)
    # HV_MOVIMM=1     build constants in registers instead of loading them from the pool
    # HV_SYNC_WAIT=1  wait for TLBI acknowledgements instead of leaving the CPU free-running
    # HV_REVIVE=1     put back stale blocks whose instructions did not change (branch hv-revive-ab; off)
    """

    var body: some View {
        Form {
            Section {
                TextEditor(text: $text)
                    .font(.system(size: 12, design: .monospaced))
                    .autocorrectionDisabled()
                    .textInputAutocapitalization(.never)
                    .frame(minHeight: 240)
            } header: {
                Text("Extra engine settings")
            } footer: {
                Text("One KEY=VALUE per line; # starts a comment. A Mac reads these when it starts, so start it again to apply them. Documents/henge-env.txt, when it exists, overrides this. Unknown names are passed through and do nothing.")
            }
            Section {
                Button("Insert the examples") {
                    text = text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
                        ? Self.examples : text + "\n" + Self.examples
                }
                Button("Clear", role: .destructive) { text = "" }
                    .disabled(text.isEmpty)
            }
        }
        .navigationTitle("Engine settings")
        .navigationBarTitleDisplayMode(.inline)
    }
}
