import SwiftUI
import UIKit

/// Types into the Mac. Two invisible views take turns holding the keyboard: one that asks for the
/// on-screen keyboard, and one that doesn't, so that a hardware keyboard works whether or not that
/// is open.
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
        /// keeping the Mac small, with room for a keyboard that was gone. Stop typing as the session's
        /// controls do. A sheet taking the keyboard isn't that: it is handed back when the sheet closes.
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

        override init(frame: CGRect) {
            super.init(frame: frame)
            // Nothing of the app's and nothing of iPadOS's above the keyboard: no accessory
            // row of the Mac's keys, and no shortcut bar either.
            inputAssistantItem.leadingBarButtonGroups = []
            inputAssistantItem.trailingBarButtonGroups = []
        }

        required init?(coder: NSCoder) { fatalError("made in code") }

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

    /// One character at a time, slow and deliberate, for the login password. The
    /// pause under the Face ID sheet stops the Mac's CPUs for a moment, and the
    /// engine drops every key sent while it is not running, so each key is queued
    /// only once the Mac runs (`henge_vm_key_precise`) and sent again until taken.
    /// Each report then waits for the guest's HID driver to fetch it from the
    /// keyboard's queue (`henge_vm_key_pending`) before the hold and gap are timed:
    /// a busy login screen no longer lets a press and its release pile up as one
    /// burst the guest can miss, and a character the engine never takes ends the
    /// typing instead of being skipped. The holds and gaps are a little longer than
    /// a human's quickest tap so a loaded guest still sees every press and release
    /// as its own report, and a key already down is let go before the typing stops.
    @MainActor static func typePrecisely(_ text: String) async {
        var keyDown: UInt16?
        var shiftDown = false
        for c in text {
            if Task.isCancelled { break }
            guard let stroke = typingStroke(c) else { continue }
            if stroke.shifted {
                guard await pressPrecisely(shift, down: true) else { break }
                shiftDown = true
                try? await Task.sleep(nanoseconds: 25_000_000)
            }
            guard await pressPrecisely(stroke.code, down: true) else { break }
            keyDown = stroke.code
            try? await Task.sleep(nanoseconds: 45_000_000)
            guard await pressPrecisely(stroke.code, down: false) else { break }
            keyDown = nil
            if stroke.shifted {
                try? await Task.sleep(nanoseconds: 25_000_000)
                guard await pressPrecisely(shift, down: false) else { break }
                shiftDown = false
            }
            try? await Task.sleep(nanoseconds: 80_000_000)
        }
        if let keyDown { await releasePrecisely(keyDown) }
        if shiftDown { await releasePrecisely(shift) }
    }

    /// A key's release on the way out of `typePrecisely` (cancelled, or the engine
    /// never took a press), queued once so the Mac is not left holding it down.
    @MainActor private static func releasePrecisely(_ code: UInt16) async {
        if henge_vm_key_precise(code, 0) != 0 {
            var waited = 0
            while henge_vm_key_pending() > 0, waited < 200, !Task.isCancelled {
                try? await Task.sleep(nanoseconds: 2_000_000)
                waited += 2
            }
        }
    }

    /// Queues one key event without dropping it (waiting while the Mac is paused)
    /// and waits until the guest has fetched the report from the keyboard's queue.
    /// False when the task is cancelled or nothing moves for 15 s.
    @MainActor private static func pressPrecisely(_ code: UInt16, down: Bool) async -> Bool {
        var waited = 0
        while !Task.isCancelled {
            if henge_vm_key_precise(code, down ? 1 : 0) != 0 {
                while henge_vm_key_pending() > 0, waited < 15_000, !Task.isCancelled {
                    try? await Task.sleep(nanoseconds: 2_000_000)
                    waited += 2
                }
                return !Task.isCancelled && henge_vm_key_pending() == 0
            }
            if waited >= 15_000 { return false }
            try? await Task.sleep(nanoseconds: 50_000_000)
            waited += 50
        }
        return false
    }

    /// The key that types `c` in the layout in force: the decision `type(_:)` and
    /// the precise typer both make.
    static func typingStroke(_ c: Character) -> (code: UInt16, shifted: Bool)? {
        let layout = Self.layout
        // German and French move the letter rows themselves, so their letters come from
        // their own tables; the US and UK letter rows agree with the shared one.
        switch layout {
        case .de:
            if let code = deLetters[c] { return (code, false) }
            if let lower = c.lowercased().first, let code = deLetters[lower] { return (code, true) }
        case .fr:
            if let code = frLetters[c] { return (code, false) }
            if let lower = c.lowercased().first, let code = frLetters[lower] { return (code, true) }
        default:
            break
        }
        return stroke(for: c, in: layout)
    }

    static func type(_ c: Character) {
        if let stroke = typingStroke(c) { press(stroke.code, shifted: stroke.shifted) }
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
