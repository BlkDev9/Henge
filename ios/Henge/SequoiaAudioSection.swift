import SwiftUI

struct SequoiaAudioSection: View {
    let typeCommand: (String) -> Void

    var body: some View {
        Section("Sequoia audio") {
            Button("Type the Audio Power Saving Command") { typeCommand(Sharing.applyAudioCommand) }
            Button("Type the Restore Audio Routing Command") { typeCommand(Sharing.restoreAudioCommand) }
            Text("Keep Mac audio output on. Disabling automatic Bluetooth audio switching can save power in macOS Sequoia. Open Terminal in the Mac with its keyboard layout set to U.S., tap a command and press Return when it finishes typing. Enter your Mac password when prompted, then restart macOS.")
                .font(.footnote).foregroundStyle(.secondary)
        }
    }
}
