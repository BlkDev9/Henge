import SwiftUI
import UIKit

/// The Mac's own Touch Bar, streamed out of the guest and drawn in a popup above the on-screen keyboard.
/// Henge Helper turns on macOS's built-in Touch Bar simulator — the DFR display the system
/// draws its Touch Bar into for a Mac without the hardware — and posts the strip's frames
/// here; the touches this device makes go back to the Mac as the Touch Bar display's own
/// clicks. What is drawn is the system's Touch Bar (the Control Strip and the focused app's
/// items), so any Mac model has one. Settings › Keyboard holds the switch, on by default
/// (`TouchBarRelay.settingKey`).
@MainActor final class TouchBarRelay: ObservableObject {
    static let shared = TouchBarRelay()
    static let settingKey = "henge.touchBar"
    /// What the switch shows before anyone has touched it: on — the bar is the keyboard's
    /// own strip, and a Mac without it reads as missing something.
    static let defaultOn = true

    /// One strip as the helper sent it: the picture, and the pixels the helper named for it.
    struct Strip {
        let image: UIImage
        let width: Int
        let height: Int
    }

    @Published private(set) var strip: Strip?
    /// The guest's Touch Bar is being shown, or is known to be on its way: the helper's ask has
    /// been answered and its first strip frame is back. The typing loupe only leaves the strip
    /// its place then — before that there is no Touch Bar to stand above, so the loupe sits
    /// right over the keyboard and rises when the bar comes in.
    @Published private(set) var ready = false
    /// What Guest Tools can do for the Touch Bar, as the helper's version says: not running
    /// (`missing`), running an older helper that never asks for the bar (`outdated`: the set
    /// up command run again updates it), or a current helper (`current`). The waiting strip
    /// says which, so an installed Guest Tools from an older build no longer reads as a Mac
    /// without it.
    enum MacHelper: Equatable { case unknown, missing, outdated, current }
    @Published private(set) var helper: MacHelper = .unknown
    /// The last strip ever taken, kept after `strip` goes: its shape is what the guest's
    /// Touch Bar really is, so the waiting strip stands as tall as the bar before the
    /// first frame of a boot arrives (a Mac's DFR is not always the 2170 x 60 guess).
    private(set) var lastStrip: Strip?
    /// Whether the guest has been asked for the Touch Bar (a Mac runs with the switch on).
    private var wanted = false
    private var poller: Task<Void, Never>?
    /// The frame sink is registered once for the relay's life; it fires for every Mac.
    private var sinkRegistered = false
    /// The last frame taken, so the same strip arriving again is not decoded, published or
    /// redrawn: most polls find nothing new at all.
    private var last: Data?
    /// A frame is being decoded off the main actor: a frame that arrives meanwhile is
    /// kept as the newest pending one (latest wins), so the main thread never waits on a
    /// JPEG or pixel decode for the bar.
    private var decoding = false
    private var pending: (data: Data, width: Int, height: Int, fmt: Int32)?
    /// Whether the waiting strip has had its say this boot (once only): it is set when its
    /// five seconds are over and it has closed, never as it appears — the popup is drawn
    /// again while the notice is up (the keyboard's own inset as it rises, the loupe's
    /// picture), and a flag set at the strip's first appearance took the waiting strip
    /// away before the first frame showed it. Deliberately not published: setting it must
    /// not redraw the popup that reads it as it appears.
    private(set) var noticeShown = false

    /// A Mac session is starting: the waiting strip may show once this boot.
    func bootStarted() { noticeShown = false }

    /// The waiting strip has said its piece and closed — no more this boot.
    func noticeShownNow() { noticeShown = true }

    /// Asks the guest for the Touch Bar, or stops asking. Called by the session as it appears
    /// and goes, and as the switch changes. Frames arrive pushed — the store tells this relay
    /// when the guest drew a new one, and the poll is only the backstop that keeps the
    /// helper's state fresh when a Mac never sends a frame.
    func setWanted(_ on: Bool) {
        registerSinkOnce()
        guard on != wanted else { return }
        wanted = on
        henge_share_set_touchbar(on ? 1 : 0)
        poller?.cancel()
        poller = nil
        if on {
            poller = Task { [weak self] in
                while !Task.isCancelled {
                    try? await Task.sleep(nanoseconds: 100_000_000)
                    guard let self, self.wanted else { return }
                    self.take()
                }
            }
        } else {
            strip = nil
            ready = false
            last = nil
            pending = nil
            decoding = false
            helper = .unknown
        }
    }

    /// Registers the frame sink once: the engine's store calls it from its own queue when a
    /// new strip is stored (the panel's, or the helper's JPEG), and the take happens here on
    /// the main actor — the difference between the bar moving with the guest and a bar that
    /// lags its poll behind everything.
    private func registerSinkOnce() {
        guard !sinkRegistered else { return }
        sinkRegistered = true
        let block: @convention(c) (UnsafeMutableRawPointer?) -> Void = { ctx in
            guard let ctx else { return }
            let relay = Unmanaged<TouchBarRelay>.fromOpaque(ctx).takeUnretainedValue()
            DispatchQueue.main.async { relay.frameArrived() }
        }
        henge_share_touchbar_frame_sink(block, Unmanaged.passUnretained(self).toOpaque())
    }

    /// A frame was stored: take it now, on the main actor.
    fileprivate func frameArrived() {
        take()
    }

    /// One touch on the strip: phase 0 down, 1 drag, 2 up; x and y across it 0..1.
    func touch(_ phase: Int32, x: Double, y: Double) {
        henge_share_touchbar_touch(phase, x, y)
    }

    /// Draws the newest frame the guest sent, if one came since the last poll.
    private func take() {
        if !ready && henge_share_touchbar_ready() != 0 { ready = true }
        checkHelper()
        var n = 0
        var w: Int32 = 0, h: Int32 = 0
        var fmt: Int32 = 0
        guard let p = henge_share_take_touchbar_frame(&n, &w, &h, &fmt) else { return }
        // The bytes are borrowed from the store's copy and owned from here: no second
        // copy is made on the main thread.
        let data = Data(bytesNoCopy: p, count: n, deallocator: .free)
        guard data != last else { return }
        last = data
        if decoding {
            pending = (data, Int(w), Int(h), fmt)
            return
        }
        decode(data: data, width: Int(w), height: Int(h), fmt: fmt)
    }

    /// Decodes one frame off the main actor, then hands the picture back to publish.
    private func decode(data: Data, width: Int, height: Int, fmt: Int32) {
        decoding = true
        Task { [weak self] in
            let image = await Task.detached(priority: .userInitiated) {
                Self.picture(from: data, width: width, height: height, fmt: fmt)
            }.value
            self?.finishDecode(image: image, width: width, height: height)
        }
    }

    /// The decoded strip goes up on the main actor; a newer frame that arrived during
    /// the decode is taken next, so the bar always ends on the latest picture.
    private func finishDecode(image: UIImage?, width: Int, height: Int) {
        decoding = false
        guard wanted else {
            pending = nil
            return
        }
        if let image {
            let strip = Strip(image: image, width: width, height: height)
            lastStrip = strip
            if self.strip == nil { // the log's one line that says the device did receive a strip
                HengeLog.log("touchbar", "first strip \(width)x\(height), ready")
            }
            self.strip = strip
            ready = true
        }
        if let next = pending {
            pending = nil
            decode(data: next.data, width: next.width, height: next.height, fmt: next.fmt)
        }
    }

    /// The frame as a display-ready picture: fmt 0 is the helper's JPEG; fmt 1 is the
    /// emulated panel's BGR888 rows, so TouchBarServer's own drawing of the strip shows
    /// without an encoder between. Decoded before it is published, so a strip that
    /// decodes on the draw never shows the popup's black a beat before its picture.
    private nonisolated static func picture(from data: Data, width: Int, height: Int, fmt: Int32) -> UIImage? {
        let image: UIImage?
        if fmt == 1, width > 0, height > 0, data.count == width * height * 3,
           let provider = CGDataProvider(data: data as CFData),
           let cg = CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 24,
                            bytesPerRow: width * 3, space: CGColorSpaceCreateDeviceRGB(),
                            bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.none.rawValue),
                            provider: provider, decode: nil, shouldInterpolate: false,
                            intent: .defaultIntent) {
            image = UIImage(cgImage: cg)
        } else {
            image = UIImage(data: data)
        }
        guard let image else { return nil }
        return image.preparingForDisplay() ?? image
    }

    /// Which Guest Tools the Mac has, from the version its requests carry: a helper heard from
    /// within the last 40 s whose version is below `Sharing.touchBarHelperVersion` is an older
    /// build, one heard from at the needed version is current, and one not heard from is not
    /// running. Asking for the strip is not evidence of currency: every helper that has the
    /// Touch Bar asks for it, including one from before the log reporting, which asks and then
    /// draws nothing -- so only the version tells the two apart. A change is logged once, so
    /// the session's log says why no bar came.
    private func checkHelper() {
        let seen = henge_share_agent_seen()
        let running = seen >= 0 && seen < 40
        let state: MacHelper
        if !running {
            state = .missing
        } else if henge_share_agent_version() >= Sharing.touchBarHelperVersion {
            state = .current
        } else {
            state = .outdated
        }
        guard state != helper else { return }
        helper = state
        switch state {
        case .outdated:
            HengeLog.log("touchbar", "Guest Tools is out of date: run Set Up Guest Tools again")
        case .current:
            HengeLog.log("touchbar", "Guest Tools is current")
        case .missing, .unknown:
            break
        }
    }
}

/// The popup's look: black fill — the strip's own black, and upright the window behind the
/// popup is black as well — inside a rounded rectangle. Only in landscape, where the popup
/// floats over the Mac's picture, it wears the display's faint rim so its edge reads.
private struct TouchBarPopup: ViewModifier {
    let landscape: Bool

    func body(content: Content) -> some View {
        let shape = RoundedRectangle(cornerRadius: TouchBarShelf.corner, style: .continuous)
        content
            .background(Color.black, in: shape)
            .clipShape(shape)
            .overlay {
                if landscape {
                    shape.stroke(Color.white.opacity(0.16), lineWidth: 0.5)
                }
            }
    }
}

/// The esc key at the Touch Bar's left: its own key cap, as the MacBook Pro's is — a separate
/// key with a gap to the glass, not part of it. A press sends the Esc key to the Mac, held
/// while the finger stays on the cap (SessionView's cancel does the same through the HID).
private struct TouchBarEscapeKey: View {
    let glass: CGFloat
    let landscape: Bool
    @State private var down = false

    var body: some View {
        // The cap is as tall as the Touch Bar's glass popup beside it (its padding
        // included), as the MacBook Pro's key sits flush with the strip's height, and
        // its corners round like the glass's own.
        let capHeight = glass + 2 * TouchBarShelf.padding
        let shape = RoundedRectangle(cornerRadius: min(capHeight * 0.27, TouchBarShelf.corner),
                                     style: .continuous)
        return Text("esc")
            .font(.system(size: max(glass * 0.42, 9), weight: .medium, design: .rounded))
            .foregroundStyle(Color.white.opacity(down ? 0.95 : 0.82))
            // The label sits at the cap's left edge, as the MacBook Pro's key prints it,
            // not centred in the cap.
            .padding(.leading, capHeight * 0.3)
            .frame(width: glass * TouchBarShelf.escWidthRatio, height: capHeight, alignment: .leading)
            .background(shape.fill(Color(white: down ? 0.10 : 0.16)))
            .overlay {
                if landscape {
                    shape.strokeBorder(Color.white.opacity(0.10), lineWidth: 0.5)
                }
            }
            .contentShape(shape)
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { _ in
                        guard !down else { return }
                        down = true
                        henge_vm_key_hid(0x29, 1) /* Escape */
                    }
                    .onEnded { _ in
                        down = false
                        henge_vm_key_hid(0x29, 0)
                    }
            )
            .accessibilityLabel("Escape")
    }
}

/// The Touch Bar as a picture inside its popup: the frame the Mac drew, and a finger's
/// touches sent back across the strip. The bar is one row, so a touch's place along it is
/// all that is sent; the taller frame is only a touchable margin for a thumb. The esc key
/// stands at the row's left, outside the glass, as the MacBook Pro's does.
struct TouchBarStrip: View {
    let strip: TouchBarRelay.Strip
    let landscape: Bool
    @State private var touching = false

    var body: some View {
        GeometryReader { geo in
            let inner = max(geo.size.width - 2 * TouchBarShelf.padding, 1)
            let aspect = CGFloat(max(strip.width, 1)) / CGFloat(max(strip.height, 1))
            // The glass height the row affords: its own width's share, never taller than
            // the row leaves, so a too-tall strip letterboxes instead of stretching.
            let glass = min(max(geo.size.height - 2 * TouchBarShelf.padding, 1),
                            TouchBarShelf.escLayout(inner: inner, aspect: aspect).glass)
            HStack(alignment: .center, spacing: glass * TouchBarShelf.escGapRatio) {
                TouchBarEscapeKey(glass: glass, landscape: landscape)
                // The picture spans the popup's inner width at its own shape, and the touch
                // is read over the picture's own frame. Dividing by a wider frame (the
                // picture aspect-fit inside it) placed every touch left of where it landed,
                // by more the further right it was; the popup's padding round the picture
                // is not part of the Mac's strip either.
                let width = glass * aspect
                Image(uiImage: strip.image)
                    .resizable()
                    .interpolation(.high)
                    // A new frame swaps the picture in place — no fade, no motion —
                    // without silencing the slide the whole popup takes as it rises:
                    // the no-animation transaction used to sit on the image and cut
                    // the image out of the popup's own transition, so the background
                    // slid up while the picture stayed at its place.
                    .animation(nil, value: strip.image)
                    .frame(width: width, height: glass)
                    .contentShape(Rectangle())
                    .gesture(
                        DragGesture(minimumDistance: 0)
                            .onChanged { value in
                                let x = Double(min(max(value.location.x / width, 0), 1))
                                if touching {
                                    TouchBarRelay.shared.touch(1, x: x, y: 0.5)
                                } else {
                                    touching = true
                                    TouchBarRelay.shared.touch(0, x: x, y: 0.5)
                                }
                            }
                            .onEnded { value in
                                let x = Double(min(max(value.location.x / width, 0), 1))
                                TouchBarRelay.shared.touch(2, x: x, y: 0.5)
                                touching = false
                            }
                    )
                    .accessibilityLabel("Mac Touch Bar")
                    .padding(TouchBarShelf.padding)
                    .modifier(TouchBarPopup(landscape: landscape))
            }
            .frame(width: geo.size.width, height: geo.size.height, alignment: .center)
        }
    }
}

/// The popup's place while the guest has not sent a strip: black, the shape of the Touch
/// Bar, with an info sign and the line that says what is waited for. It shows once a boot
/// for five seconds; then the line blurs away by the page titles' own swap (`deskTitle`)
/// and the popup closes downward out of the way, until a real strip arrives and takes its
/// place. The esc key stands at its left, as it will beside the strip itself.
struct TouchBarWaitingStrip: View {
    let text: String
    let landscape: Bool
    let glass: CGFloat
    let onShown: () -> Void
    @State private var line = true
    @State private var closed = false
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        HStack(alignment: .center, spacing: glass * TouchBarShelf.escGapRatio) {
            TouchBarEscapeKey(glass: glass, landscape: landscape)
            ZStack {
                if line {
                    HStack(spacing: 5) {
                        Image(systemName: "info.circle.fill")
                        Text(text)
                            .lineLimit(1)
                            .minimumScaleFactor(0.6)
                    }
                    .font(.system(size: 13, weight: .medium))
                    .foregroundStyle(Desk.dim)
                    .padding(.horizontal, 10)
                    .transition(.deskTitle)
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .padding(TouchBarShelf.padding)
            .modifier(TouchBarPopup(landscape: landscape))
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        // Closing downward, from its top edge: the top drops to meet the bottom, the
        // popup's black and rim with it, the way the strip would sink back behind the
        // keyboard.
        .scaleEffect(x: 1, y: closed ? 0 : 1, anchor: .bottom)
        .task {
            try? await Task.sleep(nanoseconds: 5_000_000_000)
            guard !Task.isCancelled else { return }
            withAnimation(reduceMotion ? nil : DeskMotion.appear) {
                line = false
                closed = true
            } completion: {
                // Marked only when the notice is over, not as it appears: while it is up
                // the popup is drawn again (the keyboard's inset rising, the loupe's
                // picture), and a notice marked at its first appearance went on the next
                // redraw, before anyone read it.
                onShown()
            }
        }
        .accessibilityElement(children: .combine)
        .accessibilityHidden(closed)
    }
}

/// The Touch Bar's popup: watches the relay itself, so a new frame redraws only this
/// view, and floats a margin in from the window's sides at the bottom clearance its caller
/// gives (`bottom`) — above the keyboard, at the window's bottom edge in the landscape
/// overlay, or above the Mac's display in the upright window. With no strip yet, the
/// waiting popup takes its place until it has had its say once a boot. The session mounts
/// it only once macOS has finished logging in.
struct TouchBarShelf: View {
    let full: CGSize
    /// How far the popup's bottom edge stands from the window's bottom: the keyboard and
    /// its gap while typing, the side margin in the landscape overlay, or the space above
    /// the Mac's display upright.
    let bottom: CGFloat
    @ObservedObject private var relay = TouchBarRelay.shared

    /// The space between the strip's picture and the popup's rounded edge, so the corners
    /// never cut the picture.
    static let padding: CGFloat = 6
    /// The space between the popup and the window's sides.
    static let side: CGFloat = 16
    /// How far the popup floats above the keyboard's top edge while the keyboard is open.
    static let gap: CGFloat = 8
    /// The popup's corner radius.
    static let corner: CGFloat = 12

    /// The esc key, mimicking the MacBook Pro's: its own key cap at the glass's left, a
    /// key's gap between it and the glass. The cap is a shade lighter than the glass, as the
    /// physical esc reads beside the bar.
    static let escWidthRatio: CGFloat = 2.2   // the cap's width, in glass heights
    static let escGapRatio: CGFloat = 0.25    // the gap cap-to-glass, in glass heights

    /// The row's esc-and-glass geometry for a strip aspect (width / height): the glass
    /// height that fits the strip, the cap and the gap beside it, and the cap's own width,
    /// into the row's inner width. Everything scales from the glass, so the cap is always a
    /// key, never a bar, at any strip size.
    static func escLayout(inner: CGFloat, aspect: CGFloat) -> (glass: CGFloat, esc: CGFloat, escGap: CGFloat) {
        let glass = max(inner, 1) / (max(aspect, 1) + escWidthRatio + escGapRatio)
        return (glass, glass * escWidthRatio, glass * escGapRatio)
    }

    /// The popup's width for a window `full` across: the window less the margin at each side.
    static func width(full: CGSize) -> CGFloat {
        max(full.width - 2 * side, 1)
    }

    /// The popup's height for a window `full` across: the strip at its own shape across the
    /// row's inner width less the esc cap and its gap (a strip the helper sent is sized to
    /// the frame it named, the waiting strip takes the last one seen — a Mac's DFR need not
    /// be 2170 x 60) — at least 26 points so its line stays legible, and the padding above
    /// and below it. The typing loupe leaves the popup and its gap their place (SessionView's
    /// `loupeRoom`).
    static func height(full: CGSize, strip: TouchBarRelay.Strip?) -> CGFloat {
        let inner = max(width(full: full) - 2 * padding, 1)
        let aspect = strip.map { CGFloat(max($0.width, 1)) / CGFloat(max($0.height, 1)) } ?? (CGFloat(2170) / 60)
        let glass = escLayout(inner: inner, aspect: aspect).glass
        return max(glass, 26) + 2 * padding
    }

    var body: some View {
        let landscape = full.width > full.height
        let width = Self.width(full: full)
        let height = Self.height(full: full, strip: relay.strip ?? relay.lastStrip)
        if let strip = relay.strip {
            placed(TouchBarStrip(strip: strip, landscape: landscape), width: width, height: height)
        } else if !relay.noticeShown {
            placed(TouchBarWaitingStrip(text: Self.waitingText(relay.helper), landscape: landscape,
                                        glass: max(height - 2 * Self.padding, 1),
                                        onShown: { relay.noticeShownNow() }),
                   width: width, height: height)
        }
    }

    /// The waiting strip's line, as Guest Tools is: not running (it is what to install),
    /// running an older helper that never asks for the bar (the set up command run again
    /// updates it), or current (the ask is with the Mac, and its bar is not drawn yet).
    static func waitingText(_ helper: TouchBarRelay.MacHelper) -> String {
        switch helper {
        case .outdated: return "Update Guest Tools to show the Touch Bar"
        case .current: return "Waiting for the Mac to draw its Touch Bar"
        case .missing, .unknown: return "Waiting for Guest Tools in order to display a Touch Bar"
        }
    }

    /// The popup's place: centred across the window, its bottom edge `bottom` clear of the
    /// window's bottom — the caller gives the clearance of whatever it stands over: the
    /// keyboard, the window's bottom edge, or the Mac's display.
    private func placed<V: View>(_ content: V, width: CGFloat, height: CGFloat) -> some View {
        content
            .frame(width: width, height: height)
            .position(x: full.width / 2, y: full.height - bottom - height / 2)
    }
}

/// The Touch Bar popup rising from below the window's bottom edge with the session's
/// bring-up (`DeskMotion.toolsRise`). The shelf's view fills the window — its popup is
/// placed inside with `.position` — so `.move(edge: .bottom)` shifted the whole container
/// by the window's height and the popup near the bottom only arrived as that travel ended.
/// The travel here is the popup's own distance from the bottom edge, so the bar itself
/// slides up into place, and back down, with the controls.
struct TouchBarRise: ViewModifier {
    let active: Bool
    let travel: CGFloat
    func body(content: Content) -> some View {
        content.offset(y: active ? travel : 0)
    }
}

extension AnyTransition {
    static func touchBarRise(travel: CGFloat) -> AnyTransition {
        .modifier(active: TouchBarRise(active: true, travel: travel),
                  identity: TouchBarRise(active: false, travel: travel))
    }
}
