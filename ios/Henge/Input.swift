import SwiftUI
import UIKit

/// Types into the Mac. Two invisible views take turns holding the keyboard: one that asks for the
/// on-screen keyboard, with a row of the Mac's own keys above it, and one that doesn't, so that a
/// hardware keyboard works whether or not that is open.
struct KeyboardCatcher: UIViewRepresentable {
    @Binding var active: Bool

    func makeUIView(context: Context) -> Holder { Holder() }

    func updateUIView(_ view: Holder, context: Context) {
        view.typer.onHide = { active = false }
        view.typing = active
        DispatchQueue.main.async { view.takeKeyboard() }
    }

    final class Holder: UIView {
        let listener = KeyListener()
        let typer = CatcherView()
        var typing = false
        private var hiding: NSObjectProtocol?

        override init(frame: CGRect) {
            super.init(frame: frame)
            addSubview(listener)
            addSubview(typer)
            hiding = NotificationCenter.default.addObserver(forName: UIResponder.keyboardWillHideNotification,
                                                            object: nil, queue: .main) { [weak self] _ in
                self?.keyboardHid()
            }
        }

        required init?(coder: NSCoder) { fatalError("made in code") }

        deinit {
            if let hiding { NotificationCenter.default.removeObserver(hiding) }
        }

        /// iPadOS's own hide-keyboard key closes the keyboard without asking the app, which then went on
        /// keeping the Mac small, with room for a keyboard that was gone. Stop typing as the row's button does.
        /// A sheet taking the keyboard isn't that: it is handed back when the sheet closes.
        private func keyboardHid() {
            guard typing, let window, window.rootViewController?.presentedViewController == nil else { return }
            typer.onHide()
        }

        override func didMoveToWindow() {
            super.didMoveToWindow()
            takeKeyboard()
        }

        /// Called often, which also takes the keyboard back after a sheet has had it.
        func takeKeyboard() {
            guard let window, window.rootViewController?.presentedViewController == nil else { return }
            let holder: UIView = typing ? typer : listener
            if !holder.isFirstResponder { holder.becomeFirstResponder() }
        }
    }

    /// Whichever view holds the keyboard hears a hardware keyboard's keys here.
    class KeyListener: UIView {
        override var canBecomeFirstResponder: Bool { true }
        /// Fingers belong to the session (they drive the Mac's trackpad), not to iPadOS's undo/copy/paste bar.
        override var editingInteractionConfiguration: UIEditingInteractionConfiguration { .none }

        override func pressesBegan(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
            let rest = HardwareKeys.send(presses, down: true)
            if !rest.isEmpty { super.pressesBegan(rest, with: event) }
        }

        override func pressesEnded(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
            let rest = HardwareKeys.send(presses, down: false)
            if !rest.isEmpty { super.pressesEnded(rest, with: event) }
        }

        override func pressesCancelled(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
            let rest = HardwareKeys.send(presses, down: false)
            if !rest.isEmpty { super.pressesCancelled(rest, with: event) }
        }
    }

    final class CatcherView: KeyListener, UIKeyInput {
        var onHide: () -> Void = {}
        private lazy var row: UIHostingController<ModifierRow> = {
            let host = UIHostingController(rootView: ModifierRow(hide: { [weak self] in self?.onHide() }))
            host.sizingOptions = []
            host.view.backgroundColor = .clear
            host.view.frame = CGRect(x: 0, y: 0, width: UIScreen.main.bounds.width, height: 56)
            host.view.autoresizingMask = .flexibleWidth
            return host
        }()

        override var inputAccessoryView: UIView? { row.view }
        var hasText: Bool { true }
        var autocorrectionType: UITextAutocorrectionType = .no
        var autocapitalizationType: UITextAutocapitalizationType = .none
        var spellCheckingType: UITextSpellCheckingType = .no
        var smartQuotesType: UITextSmartQuotesType = .no
        var smartDashesType: UITextSmartDashesType = .no

        func insertText(_ text: String) {
            guard !HardwareKeys.keyJustPressed else { return }
            for c in text { Keys.type(c) }
            StickyKeys.shared.releaseAll()
        }

        func deleteBackward() {
            guard !HardwareKeys.keyJustPressed else { return }
            Keys.press(Keys.backspace)
            StickyKeys.shared.releaseAll()
        }
    }
}

/// Linux input key codes, which the Mac's keyboard device takes.
enum Keys {
    static let backspace: UInt16 = 14
    static let shift: UInt16 = 42
    static let escape: UInt16 = 1
    static let tab: UInt16 = 15
    static let control: UInt16 = 29
    static let option: UInt16 = 56
    static let command: UInt16 = 125
    static let up: UInt16 = 103
    static let left: UInt16 = 105
    static let right: UInt16 = 106
    static let down: UInt16 = 108

    /// The layout every keystroke is translated through before it reaches the guest: the
    /// one chosen in Settings › Keyboard, read at the moment of the keypress so a change
    /// there takes effect in a running session at once. The guest's own input source then
    /// reads the HID codes this produces, so the two have to agree — that agreement is
    /// what the setting is for. Automatic (the default) follows the layout the guest
    /// helper reports for the Mac's own input source (`Sharing.guestKeyboardLayout`),
    /// falling back to US until it has reported.
    static var layout: KeyboardLayout {
        let raw = UserDefaults.standard.string(forKey: KeyboardLayout.key) ?? KeyboardLayout.automatic.rawValue
        let chosen = KeyboardLayout(rawValue: raw) ?? .automatic
        if chosen == .automatic {
            return Sharing.reportedKeyboardLayout ?? .us
        }
        return chosen
    }

    private static let letters: [Character: UInt16] = [
        "q": 16, "w": 17, "e": 18, "r": 19, "t": 20, "y": 21, "u": 22, "i": 23, "o": 24, "p": 25,
        "a": 30, "s": 31, "d": 32, "f": 33, "g": 34, "h": 35, "j": 36, "k": 37, "l": 38,
        "z": 44, "x": 45, "c": 46, "v": 47, "b": 48, "n": 49, "m": 50,
    ]
    private static let plain: [Character: UInt16] = [
        "1": 2, "2": 3, "3": 4, "4": 5, "5": 6, "6": 7, "7": 8, "8": 9, "9": 10, "0": 11,
        "-": 12, "=": 13, "\t": 15, "[": 26, "]": 27, "\n": 28, ";": 39, "'": 40, "`": 41, "\\": 43,
        ",": 51, ".": 52, "/": 53, " ": 57,
    ]
    private static let shifted: [Character: UInt16] = [
        "!": 2, "@": 3, "#": 4, "$": 5, "%": 6, "^": 7, "&": 8, "*": 9, "(": 10, ")": 11,
        "_": 12, "+": 13, "{": 26, "}": 27, ":": 39, "\"": 40, "~": 41, "|": 43,
        "<": 51, ">": 52, "?": 53,
    ]

    /// One character in one layout: the physical key to press, and whether Shift goes
    /// with it, so the guest — reading it through its own input source — produces the
    /// character that was meant. Lowercase letters come through as their physical key
    /// (the letter rows agree across the layouts offered; what differs is the symbols
    /// and the digit row), so they need no table.
    static func stroke(for c: Character, in layout: KeyboardLayout) -> (code: UInt16, shifted: Bool)? {
        if let code = letters[c] { return (code, false) }
        if let lower = c.lowercased().first, let code = letters[lower] { return (code, true) }
        switch layout {
        case .automatic, .us:
            if let code = plain[c] { return (code, false) }
            if let code = shifted[c] { return (code, true) }
        case .uk:
            if let code = ukPlain[c] { return (code, false) }
            if let code = ukShifted[c] { return (code, true) }
        case .de:
            if let code = dePlain[c] { return (code, false) }
            if let code = deShifted[c] { return (code, true) }
        case .fr:
            if let code = frPlain[c] { return (code, false) }
            if let code = frShifted[c] { return (code, true) }
        }
        return nil
    }

    /// UK: `@` and `"` swap places with `~` and `#`, `£` sits on Shift-3, and the key
    /// beside the left Shift is \ with ~ above it.
    private static let ukPlain: [Character: UInt16] = [
        "1": 2, "2": 3, "3": 4, "4": 5, "5": 6, "6": 7, "7": 8, "8": 9, "9": 10, "0": 11,
        "-": 12, "=": 13, "\t": 15, "[": 26, "]": 27, "\n": 28, ";": 39, "'": 40, "`": 43, "\\": 100,
        ",": 51, ".": 52, "/": 53, " ": 57, "#": 50,
    ]
    private static let ukShifted: [Character: UInt16] = [
        "!": 2, "\"": 3, "£": 4, "$": 5, "%": 6, "^": 7, "&": 8, "*": 9, "(": 10, ")": 11,
        "_": 12, "+": 13, "{": 26, "}": 27, ":": 39, "@": 40, "¦": 41, "~": 43, "|": 100,
        "<": 51, ">": 52, "?": 53,
    ]

    /// German (QWERTZ): Y and Z trade places, the digit row picks up § ! " $ % & / ( ) =,
    /// and `- _ ; : ' " ( ) =` sit where a US board has `[ ] ; ' ` \` and `, . /` —
    /// the letter rows move with them, so they are tabled here rather than shared.
    private static let deLetters: [Character: UInt16] = [
        "q": 16, "w": 17, "e": 18, "r": 19, "t": 20, "y": 28, "u": 22, "i": 23, "o": 24, "p": 25,
        "a": 30, "s": 31, "d": 32, "f": 33, "g": 34, "h": 35, "j": 36, "k": 37, "l": 38,
        "z": 21, "x": 45, "c": 46, "v": 47, "b": 48, "n": 49, "m": 50,
    ]
    private static let dePlain: [Character: UInt16] = [
        "1": 2, "2": 3, "3": 4, "4": 5, "5": 6, "6": 7, "7": 8, "8": 9, "9": 10, "0": 11,
        "ß": 12, "\t": 15, "ü": 26, "+": 27, "\n": 28, "ö": 39, "ä": 40, "^": 41, ",": 51, ".": 52, "-": 53, " ": 57,
    ]
    private static let deShifted: [Character: UInt16] = [
        "!": 2, "\"": 3, "§": 4, "$": 5, "%": 6, "&": 7, "/": 8, "(": 9, ")": 10, "=": 11,
        "?": 12, "*": 27, "Ö": 39, "Ä": 40, "°": 41, ";": 51, ":": 52, "_": 53,
        "@": 16, "€": 18,
    ]

    /// French (AZERTY): the letter rows themselves move — A and Q, Z and W, M sits where
    /// `;` was — and the digit row types letters unshifted, so digits take Shift.
    private static let frLetters: [Character: UInt16] = [
        "a": 16, "z": 25, "e": 18, "r": 19, "t": 20, "y": 21, "u": 22, "i": 23, "o": 24, "p": 26,
        "q": 30, "s": 31, "d": 32, "f": 33, "g": 34, "h": 35, "j": 36, "k": 37, "l": 38, "m": 39,
        "w": 44, "x": 45, "c": 46, "v": 47, "b": 48, "n": 49, "ô": 40,
    ]
    private static let frPlain: [Character: UInt16] = [
        "\t": 15, "²": 41, "\n": 28, ",": 51, ";": 52, ":": 53, " ": 57,
        "1": 2, "2": 3, "3": 4, "4": 5, "5": 6, "6": 7, "7": 8, "8": 9, "9": 10, "0": 11,
    ]
    private static let frShifted: [Character: UInt16] = [
        "&": 2, "é": 3, "\"": 4, "'": 5, "(": 6, "-": 7, "è": 8, "_": 9, "ç": 10, "à": 11,
        ")": 12, "~": 26, "¨": 39, "^": 40, "@": 27, "?": 51, ".": 52, "/": 53,
        "É": 3, "È": 8, "Ç": 10, "À": 11, "Î": 23, "Ï": 24, "Ô": 40,
    ]

    static func press(_ code: UInt16, shifted: Bool = false) {
        if shifted { henge_vm_key(shift, 1) }
        henge_vm_key(code, 1)
        henge_vm_key(code, 0)
        if shifted { henge_vm_key(shift, 0) }
    }

    /// A letter (or space) with a modifier held.
    static func chord(_ modifier: UInt16, _ c: Character) {
        henge_vm_key(modifier, 1)
        type(c)
        henge_vm_key(modifier, 0)
    }

    /// One character at a time, for what the Mac has to keep up with.
    @MainActor static func typeSlowly(_ text: String) async {
        for c in text {
            type(c)
            try? await Task.sleep(nanoseconds: 25_000_000)
        }
    }

    static func type(_ c: Character) {
        let layout = Self.layout
        // German and French move the letter rows themselves, so their letters come from
        // their own tables; the US and UK letter rows agree with the shared one.
        switch layout {
        case .de:
            if let code = deLetters[c] { press(code); return }
            if let lower = c.lowercased().first, let code = deLetters[lower] { press(code, shifted: true); return }
        case .fr:
            if let code = frLetters[c] { press(code); return }
            if let lower = c.lowercased().first, let code = frLetters[lower] { press(code, shifted: true); return }
        default:
            break
        }
        if let stroke = stroke(for: c, in: layout) { press(stroke.code, shifted: stroke.shifted) }
    }
}

/// The keyboard layout Henge translates keystrokes through (Settings › Keyboard): the
/// physical key and Shift state that make the guest produce the character meant, when
/// the guest's own input source is the same layout. Read at every keypress
/// (`Keys.layout`), so changing it mid-session applies at once.
///
/// Automatic is not a layout: it follows the input source the guest helper reports
/// (`Sharing.guestKeyboardLayout`), itself matched to a layout here, and falls back to
/// US until the helper has reported — one that reports an unsupported source reports
/// nothing, and US stands.
enum KeyboardLayout: String, CaseIterable, Identifiable {
    case automatic, us, uk, de, fr

    static let key = "henge.keyboardLayout"

    var id: String { rawValue }
    var title: String {
        switch self {
        case .automatic: return "Automatic"
        case .us: return "US"
        case .uk: return "British"
        case .de: return "German"
        case .fr: return "French"
        }
    }

    /// The layout a guest input source id (as the helper reports it: `com.apple.keylayout.US`,
    /// `com.apple.keylayout.German`, …) belongs to, or nil where Henge translates none —
    /// an unsupported source reports nothing, and `Keys.layout` keeps its US fallback.
    static func layout(forSourceID sourceID: String) -> KeyboardLayout? {
        let name = sourceID.lowercased()
        if name.contains("german") || name.contains("deutsch") { return .de }
        if name.contains("french") || name.contains("fran") || name.contains("azerty") { return .fr }
        if name.contains("british") || name.contains("uk") { return .uk }
        if name.contains("us") || name.contains("american") || name.contains("ansi") { return .us }
        return nil
    }
}

/// ⌃, ⌥ and ⌘ stay down from a tap until the next key or click, so a shortcut takes one finger.
final class StickyKeys: ObservableObject {
    static let shared = StickyKeys()
    @Published private(set) var down: Set<UInt16> = []

    func toggle(_ code: UInt16) {
        if down.contains(code) {
            henge_vm_key(code, 0)
            down.remove(code)
        } else {
            henge_vm_key(code, 1)
            down.insert(code)
        }
    }

    func releaseAll() {
        guard !down.isEmpty else { return }
        for code in down { henge_vm_key(code, 0) }
        down.removeAll()
    }
}

/// The keys an on-screen keyboard doesn't have, in the slot above it.
struct ModifierRow: View {
    let hide: () -> Void
    @ObservedObject private var sticky = StickyKeys.shared

    var body: some View {
        HStack(spacing: 5) {
            HeldKey(label: "esc", code: Keys.escape)
            HeldKey(label: "tab", code: Keys.tab)
            modifier("⌃", Keys.control, "Control")
            modifier("⌥", Keys.option, "Option")
            modifier("⌘", Keys.command, "Command")
            HeldKey(label: "←", code: Keys.left)
            HeldKey(label: "↑", code: Keys.up)
            HeldKey(label: "↓", code: Keys.down)
            HeldKey(label: "→", code: Keys.right)
            Button(action: hide) {
                Image(systemName: "keyboard.chevron.compact.down")
                    .font(.system(size: 13, weight: .semibold))
                    .foregroundStyle(Desk.text)
                    .frame(maxWidth: .infinity, maxHeight: .infinity)
                    .background(Desk.raised, in: RoundedRectangle(cornerRadius: 9, style: .continuous))
            }
            .accessibilityLabel("Hide keyboard")
        }
        .padding(.horizontal, 6)
        .padding(.vertical, 6)
        .frame(height: 56)
    }

    private func modifier(_ symbol: String, _ code: UInt16, _ name: String) -> some View {
        let on = sticky.down.contains(code)
        return Button {
            sticky.toggle(code)
            UIImpactFeedbackGenerator(style: .light).impactOccurred()
        } label: {
            Text(symbol)
                .font(.system(size: 15, weight: .semibold))
                .foregroundStyle(on ? Color.white : Desk.text)
                .frame(maxWidth: .infinity, maxHeight: .infinity)
                .background(on ? Desk.accent : Desk.raised, in: RoundedRectangle(cornerRadius: 9, style: .continuous))
        }
        .accessibilityLabel(name)
    }
}

/// A key that goes down when touched and up when let go, so holding it repeats as on a Mac.
private struct HeldKey: View {
    let label: String
    let code: UInt16
    @State private var down = false

    var body: some View {
        Text(label)
            .font(.system(size: 13, weight: .semibold))
            .foregroundStyle(Desk.text)
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .background(down ? Desk.accent : Desk.raised, in: RoundedRectangle(cornerRadius: 9, style: .continuous))
            .contentShape(Rectangle())
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { _ in
                        guard !down else { return }
                        down = true
                        henge_vm_key(code, 1)
                        UIImpactFeedbackGenerator(style: .light).impactOccurred()
                    }
                    .onEnded { _ in
                        down = false
                        henge_vm_key(code, 0)
                        StickyKeys.shared.releaseAll()
                    }
            )
            .accessibilityLabel(label)
    }
}
