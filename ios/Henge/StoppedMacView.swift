import SwiftUI

/// How a Mac ended badly, over a stopped session: a crash, a panic or an unexpected stop,
/// with the way back in. A clean shutdown never reaches this view — the session closes the
/// moment the guest is gone (see SessionView's `run`).
struct StoppedMacView: View {
    let outcome: Int32
    let reason: String
    var start: (() -> Void)? = nil
    let close: () -> Void
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    private var title: String {
        switch outcome {
        case Int32(HENGE_VM_OUTCOME_RESTART.rawValue): return "Mac requested a restart"
        case Int32(HENGE_VM_OUTCOME_HOST_STOP.rawValue): return "Mac stopped"
        case Int32(HENGE_VM_OUTCOME_PANIC.rawValue): return "Mac panicked"
        default: return "Mac stopped unexpectedly"
        }
    }

    private var detail: String {
        let next = "You can start this Mac again or return to your Macs."
        switch outcome {
        case Int32(HENGE_VM_OUTCOME_HOST_STOP.rawValue): return next
        case Int32(HENGE_VM_OUTCOME_RESTART.rawValue): return "The Mac is ready to start again."
        default: return "The Mac stopped: \(reason). " + next
        }
    }

    var body: some View {
        VStack(spacing: 14) {
            Image(systemName: "power").font(.system(size: 30))
                .contentTransition(.symbolEffect(.replace.downUp))
                .animation(reduceMotion ? nil : DeskMotion.press, value: title)
            Text(title).font(.headline)
            Text(detail).font(.subheadline).foregroundStyle(.white.opacity(0.7))
                .multilineTextAlignment(.center)
            if let start { Button("Start Mac", action: start).buttonStyle(.borderedProminent) }
            Button("Close", action: close).buttonStyle(.bordered)
        }
        .foregroundStyle(.white)
        .padding(24)
        .frame(maxWidth: 360)
        .background(Color(white: 0.10), in: RoundedRectangle(cornerRadius: 22))
        .accessibilityIdentifier("stopped-mac")
    }
}
