import ImageIO
import QuartzCore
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

    /// One strip as the guest sent it: the picture and the pixels the guest named for it.
    /// The shape is published once (and again only if its dimensions change); later frames
    /// of the same shape go straight to the picture view through `latestImage`, so drawing
    /// one never waits for SwiftUI to re-evaluate the shelf.
    struct Strip {
        let image: CGImage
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
    /// The newest decoded picture, even between frames of the same shape: a newly attached
    /// picture view takes it at once, and every frame after that is set straight on the
    /// views' layers.
    private(set) var latestImage: CGImage?
    /// Whether the guest has been asked for the Touch Bar (a Mac runs with the switch on).
    private var wanted = false
    private var poller: Task<Void, Never>?
    /// The frame sink is registered once for the relay's life; it fires for every Mac.
    private var sinkRegistered = false
    /// A frame is being decoded off the main thread: a frame that arrives meanwhile is
    /// kept as the newest pending one (latest wins), so the main thread never waits on a
    /// JPEG or pixel decode for the bar.
    private var decoding = false
    private var pending: (data: Data, width: Int, height: Int, fmt: Int32)?
    /// Bumped when the bar is reset, so a decode still in flight from the old session
    /// cannot publish its picture over the new one.
    private var decodeToken = 0
    /// The picture views showing the strip (normally one; a transition may briefly have
    /// two). Their layers are updated straight from the decode queue's main-thread hop.
    private var observers: [TouchBarPictureObserver] = []
    private let decodeQueue = DispatchQueue(label: "henge.touchbar.decode", qos: .userInteractive)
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
                    self.poll()
                }
            }
        } else {
            decodeToken += 1
            strip = nil
            ready = false
            latestImage = nil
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

    /// One touch on the strip: phase 0 down, 1 drag, 2 up; x and y across the strip 0..1.
    func touch(_ phase: Int32, x: Double, y: Double) {
        henge_share_touchbar_touch(phase, x, y)
    }

    /// Shows the strip picture on a view: the current picture at once, and every later
    /// frame as it decodes, without a SwiftUI body evaluation on the frame path.
    func attach(_ view: TouchBarPictureView) {
        observers.removeAll { $0.view == nil }
        if !observers.contains(where: { $0.view === view }) {
            observers.append(TouchBarPictureObserver(view: view))
        }
        if let image = latestImage { view.show(image) }
    }

    func detach(_ view: TouchBarPictureView) {
        observers.removeAll { $0.view == nil || $0.view === view }
    }

    /// The waiting strip's helper state and readiness, checked on the poll's slower beat
    /// (never once per strip frame).
    private func poll() {
        if !ready && henge_share_touchbar_ready() != 0 { ready = true }
        checkHelper()
        take()
    }

    /// Takes the newest frame the guest sent, if one came since the last take.
    private func take() {
        guard wanted else { return }
        var n = 0
        var w: Int32 = 0, h: Int32 = 0
        var fmt: Int32 = 0
        guard let p = henge_share_take_touchbar_frame(&n, &w, &h, &fmt) else { return }
        // The bytes are borrowed from the store's copy and owned from here: no second
        // copy is made on the main thread.
        let data = Data(bytesNoCopy: p, count: n, deallocator: .free)
        guard w > 0, h > 0 else { return }
        if decoding {
            pending = (data, Int(w), Int(h), fmt)
            return
        }
        decode(data: data, width: Int(w), height: Int(h), fmt: fmt)
    }

    /// Decodes one frame on a dedicated background queue, then hands the picture back to
    /// the main actor. The queue is serial: one decode at a time, newest pending wins.
    private func decode(data: Data, width: Int, height: Int, fmt: Int32) {
        decoding = true
        decodeToken &+= 1
        let token = decodeToken
        decodeQueue.async { [weak self] in
            let image = Self.picture(from: data, width: width, height: height, fmt: fmt)
            DispatchQueue.main.async {
                guard let self else { return }
                self.finishDecode(image: image, width: width, height: height, token: token)
            }
        }
    }

    /// The decoded picture goes up on the main actor: straight onto the picture views'
    /// layers when the shape is unchanged, or as a new strip shape when it is the first
    /// frame or the guest changed its dimensions. A newer frame that arrived during the
    /// decode is taken next, so the bar always ends on the latest picture.
    private func finishDecode(image: CGImage?, width: Int, height: Int, token: Int) {
        guard token == decodeToken else { return } // the bar was reset while it decoded
        decoding = false
        guard wanted else {
            pending = nil
            return
        }
        if let image {
            if let current = strip, current.width == width, current.height == height {
                showPicture(image)
            } else {
                let next = Strip(image: image, width: width, height: height)
                lastStrip = next
                if self.strip == nil { // the log's one line that says the device did receive a strip
                    HengeLog.log("touchbar", "first strip \(width)x\(height), ready")
                }
                self.strip = next
                if !ready { ready = true }
                showPicture(image)
            }
        }
        if let next = pending {
            pending = nil
            decode(data: next.data, width: next.width, height: next.height, fmt: next.fmt)
        }
    }

    private func showPicture(_ image: CGImage) {
        latestImage = image
        for observer in observers { observer.view?.show(image) }
        observers.removeAll { $0.view == nil }
    }

    /// The frame as a picture: fmt 0 is the helper's JPEG, decoded with ImageIO; fmt 1 is
    /// the emulated panel's BGR888 rows, wrapped as a 24-bit CGImage with no copy, so
    /// TouchBarServer's own drawing of the strip shows without an encoder between. The
    /// picture view puts the CGImage straight on its layer: preparing it for display into
    /// a UIImage every frame was the cost that held the bar below its guest's frame rate.
    private nonisolated static func picture(from data: Data, width: Int, height: Int, fmt: Int32) -> CGImage? {
        if fmt == 1 {
            guard width > 0, height > 0, data.count == width * height * 3,
                  let provider = CGDataProvider(data: data as CFData) else { return nil }
            return CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 24,
                           bytesPerRow: width * 3, space: CGColorSpaceCreateDeviceRGB(),
                           bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.none.rawValue),
                           provider: provider, decode: nil, shouldInterpolate: false,
                           intent: .defaultIntent)
        }
        guard let source = CGImageSourceCreateWithData(data as CFData, nil) else { return nil }
        let options = [kCGImageSourceShouldCacheImmediately: true] as CFDictionary
        return CGImageSourceCreateImageAtIndex(source, 0, options)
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

/// A weak reference to one picture view showing the strip.
private final class TouchBarPictureObserver {
    weak var view: TouchBarPictureView?
    init(view: TouchBarPictureView) { self.view = view }
}

/// The strip's picture, drawn straight into a layer. The relay sets every decoded frame on
/// `layer.contents` with actions disabled, so the guest's frames land at display pace
/// instead of waiting behind a SwiftUI body evaluation and Image diffing.
final class TouchBarPictureView: UIView {
    override init(frame: CGRect) {
        super.init(frame: frame)
        isUserInteractionEnabled = false
        backgroundColor = .clear
        isOpaque = false
        layer.contentsGravity = .resize
        layer.magnificationFilter = .linear
        layer.minificationFilter = .linear
        layer.contentsScale = UIScreen.main.scale
    }
    required init?(coder: NSCoder) { fatalError("made in code") }

    override func didMoveToWindow() {
        super.didMoveToWindow()
        if let window { layer.contentsScale = window.screen.nativeScale }
    }

    func show(_ image: CGImage) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layer.contents = image
        CATransaction.commit()
    }
}

/// The SwiftUI bridge to the strip's picture layer.
private struct TouchBarGlass: UIViewRepresentable {
    func makeUIView(context: Context) -> TouchBarPictureView {
        let view = TouchBarPictureView(frame: .zero)
        TouchBarRelay.shared.attach(view)
        return view
    }
    func updateUIView(_ view: TouchBarPictureView, context: Context) {
        TouchBarRelay.shared.attach(view)
    }
    static func dismantleUIView(_ view: TouchBarPictureView, coordinator: ()) {
        TouchBarRelay.shared.detach(view)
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
                    shape.stroke(TouchBarShelf.glassOutlineColor, lineWidth: 0.5)
                }
            }
    }
}

/// The esc key at the Touch Bar's left: its own key cap, as the MacBook Pro's is — a separate
/// key with a gap to the glass, not part of it. Like the glass, it sits on a darker base
/// that leaves a lip under its face; a press sends the Esc key to the Mac and pushes the
/// face down onto the base, the click of a 3D key cap. The key is held while the finger
/// stays on the cap (SessionView's cancel does the same through the HID), and a tap keeps
/// the cap's face down for `minimumPress` so its click-down is seen, not just passed through.
private struct TouchBarEscapeKey: View {
    let glass: CGFloat
    let faceHeight: CGFloat
    let depth: CGFloat
    let landscape: Bool
    @State private var held = false
    @State private var down = false
    @State private var downAt = Date.distantPast
    @State private var releaseToken = 0
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    /// The shortest the cap stays down for a tap: a finger lifts before the press's spring
    /// can draw it, so the down state is kept at least this long before it lets go.
    private static let minimumPress: TimeInterval = 0.15

    var body: some View {
        // The cap is as tall as the Touch Bar glass beside it, and its corners round like
        // the glass's own.
        let capWidth = glass * TouchBarShelf.escWidthRatio
        let radius = min(faceHeight * 0.27, TouchBarShelf.corner)
        let shape = RoundedRectangle(cornerRadius: radius, style: .continuous)
        // The base is only the lip under the cap, never the area behind its top: when the
        // face slides down there is no lighter band left where the cap was.
        let lip = UnevenRoundedRectangle(topLeadingRadius: 0, bottomLeadingRadius: radius,
                                         bottomTrailingRadius: radius, topTrailingRadius: 0,
                                         style: .continuous)
        let total = faceHeight + depth
        // The cap slides down at full height: the face's top moves down by the depth, so
        // its bottom lands on the base's bottom edge and covers the lip. The rectangle
        // never changes how tall it is — only where it stands.
        let drop = down ? depth : 0
        ZStack(alignment: .top) {
            lip.fill(TouchBarShelf.depthColor)
                .frame(width: capWidth, height: depth + radius)
                .offset(y: faceHeight - radius)
            Text("esc")
                .font(.system(size: max(glass * 0.42, 9), weight: .medium, design: .rounded))
                .foregroundStyle(Color.white.opacity(down ? 0.95 : 0.82))
                // The label sits at the cap's left edge, as the MacBook Pro's key prints it,
                // not centred in the cap.
                .padding(.leading, faceHeight * 0.3)
                .frame(width: capWidth, height: faceHeight, alignment: .leading)
                .background(shape.fill(Color(white: down ? 0.10 : 0.16)))
                .overlay {
                    if landscape {
                        shape.strokeBorder(TouchBarShelf.escOutlineColor, lineWidth: 0.5)
                    }
                }
                .clipShape(shape)
                .offset(y: drop)
        }
        .frame(width: capWidth, height: total, alignment: .top)
        .contentShape(shape)
        .gesture(
            DragGesture(minimumDistance: 0)
                .onChanged { _ in
                    guard !held else { return }
                    held = true
                    releaseToken += 1
                    downAt = Date()
                    down = true
                    henge_vm_key_hid(0x29, 1) /* Escape */
                }
                .onEnded { _ in
                    guard held else { return }
                    held = false
                    henge_vm_key_hid(0x29, 0)
                    let remaining = Self.minimumPress - Date().timeIntervalSince(downAt)
                    releaseToken += 1
                    if remaining > 0 {
                        let token = releaseToken
                        DispatchQueue.main.asyncAfter(deadline: .now() + remaining) {
                            guard token == releaseToken else { return }
                            down = false
                        }
                    } else {
                        down = false
                    }
                }
        )
        .animation(reduceMotion ? nil : DeskMotion.press, value: down)
        .onDisappear {
            releaseToken += 1
            down = false
            if held {
                held = false
                henge_vm_key_hid(0x29, 0)
            }
        }
        .accessibilityLabel("Escape")
    }
}

/// The Touch Bar as a picture inside its popup: the frame the Mac drew, and a finger's
/// touches sent back across the strip. The bar is one row, so a touch's place along it is
/// all that is sent; the taller frame is only a touchable margin for a thumb. The esc key
/// stands at the row's left, outside the glass, as the MacBook Pro's does; both sit on a
/// darker base that shows as a lip below and makes them read as raised key caps.
struct TouchBarStrip: View {
    let strip: TouchBarRelay.Strip
    let landscape: Bool
    let layout: TouchBarShelf.Layout
    @State private var touching = false
    @State private var touchX = 0.5

    var body: some View {
        let aspect = CGFloat(max(strip.width, 1)) / CGFloat(max(strip.height, 1))
        let picture = CGSize(width: layout.glass * aspect, height: layout.glass)
        let shape = RoundedRectangle(cornerRadius: TouchBarShelf.corner, style: .continuous)
        HStack(alignment: .top, spacing: layout.glass * TouchBarShelf.escGapRatio) {
            TouchBarEscapeKey(glass: layout.glass, faceHeight: layout.faceHeight,
                              depth: layout.depth, landscape: landscape)
            ZStack(alignment: .top) {
                shape.fill(TouchBarShelf.glassDepthColor)
                    .frame(width: layout.faceWidth, height: layout.height)
                TouchBarGlass()
                    .frame(width: picture.width, height: picture.height)
                    // The touch is read over the picture's own bounds (the GeometryReader
                    // fills exactly that frame), so 0..1 across it is 0..1 across the Mac's
                    // strip whatever surrounds it: the esc cap, the gap or the padding.
                    .overlay {
                        GeometryReader { geo in
                            Color.clear
                                .contentShape(Rectangle())
                                .gesture(
                                    DragGesture(minimumDistance: 0)
                                        .onChanged { value in
                                            let x = Double(min(max(value.location.x / max(geo.size.width, 1), 0), 1))
                                            touchX = x
                                            if touching {
                                                TouchBarRelay.shared.touch(1, x: x, y: 0.5)
                                            } else {
                                                touching = true
                                                TouchBarRelay.shared.touch(0, x: x, y: 0.5)
                                            }
                                        }
                                        .onEnded { value in
                                            let x = Double(min(max(value.location.x / max(geo.size.width, 1), 0), 1))
                                            touchX = x
                                            TouchBarRelay.shared.touch(2, x: x, y: 0.5)
                                            touching = false
                                        }
                                )
                        }
                    }
                    .frame(width: layout.faceWidth, height: layout.faceHeight)
                    .modifier(TouchBarPopup(landscape: landscape))
                    .accessibilityLabel("Mac Touch Bar")
            }
            .frame(width: layout.faceWidth, height: layout.height, alignment: .top)
        }
        .frame(width: layout.width, height: layout.height, alignment: .top)
        .onDisappear {
            if touching {
                touching = false
                TouchBarRelay.shared.touch(2, x: touchX, y: 0.5)
            }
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
    let layout: TouchBarShelf.Layout
    let onShown: () -> Void
    @State private var line = true
    @State private var closed = false
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        let shape = RoundedRectangle(cornerRadius: TouchBarShelf.corner, style: .continuous)
        HStack(alignment: .top, spacing: layout.glass * TouchBarShelf.escGapRatio) {
            TouchBarEscapeKey(glass: layout.glass, faceHeight: layout.faceHeight,
                              depth: layout.depth, landscape: landscape)
            ZStack(alignment: .top) {
                shape.fill(TouchBarShelf.glassDepthColor)
                    .frame(width: layout.faceWidth, height: layout.height)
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
                .padding(TouchBarShelf.padding)
                .frame(width: layout.faceWidth, height: layout.faceHeight)
                .modifier(TouchBarPopup(landscape: landscape))
            }
            .frame(width: layout.faceWidth, height: layout.height, alignment: .top)
        }
        .frame(width: layout.width, height: layout.height, alignment: .top)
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
/// waiting popup takes its place until it has had its say once a boot. The esc key and the
/// glass both sit on a darker 3D base: a lip under them, the depth that makes each read as
/// a raised key.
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

    /// The 3D base under the bar and the esc key: a dark lip below each face, a share of
    /// the glass height (bounded so it stays visible on a small strip and never chunky on
    /// a large one).
    static let depthRatio: CGFloat = 0.16
    static let minDepth: CGFloat = 2.5
    static let maxDepth: CGFloat = 6
    /// The least glass height the popup gives its content, so the waiting line stays legible.
    static let minGlass: CGFloat = 26
    /// The colour of the lip under the esc cap: a shade lighter than the cap itself, so
    /// the base reads as lit behind the key.
    static let depthColor = Color(white: 0.20)
    /// The colour of the lip under the glass: darker than the esc's, so the black strip's
    /// base all but vanishes and the picture alone reads as the raised face.
    static let glassDepthColor = Color(white: 0.10)
    /// The colour of the esc cap's outline: opaque, a step lighter than the cap's own face
    /// (white 0.16), so the rim reads without any translucency.
    static let escOutlineColor = Color(white: 0.28)
    /// The colour of the glass popup's outline: opaque, but dimmer than the esc's — the
    /// strip behind it is black, so a bright rim there would glow rather than read.
    static let glassOutlineColor = Color(white: 0.18)

    /// The row's measurements for a strip shape (width / height): the whole shelf, the
    /// picture height, the face sizes including their padding, the 3D depth and the total
    /// height. Everything scales from the glass, so the esc cap is always a key, never a
    /// bar, at any strip size, and the touchable picture frame is exact.
    struct Layout {
        let width: CGFloat
        let glass: CGFloat
        let faceWidth: CGFloat
        let faceHeight: CGFloat
        let depth: CGFloat
        let height: CGFloat
    }

    /// The depth of the lip for a glass height.
    static func depth(for glass: CGFloat) -> CGFloat {
        min(max(glass * depthRatio, minDepth), maxDepth)
    }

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

    static func layout(full: CGSize, strip: TouchBarRelay.Strip?) -> Layout {
        let width = width(full: full)
        let inner = max(width - 2 * padding, 1)
        let aspect = strip.map { CGFloat(max($0.width, 1)) / CGFloat(max($0.height, 1)) } ?? (CGFloat(2170) / 60)
        let glass = escLayout(inner: inner, aspect: aspect).glass
        let faceHeight = max(glass, minGlass) + 2 * padding
        // The row's width left once the esc cap and its gap have their share; it holds the
        // glass picture plus the popup's padding at each side.
        let faceWidth = max(width - glass * (escWidthRatio + escGapRatio), 1)
        let depth = depth(for: glass)
        return Layout(width: width, glass: glass, faceWidth: faceWidth, faceHeight: faceHeight,
                      depth: depth, height: faceHeight + depth)
    }

    /// The shelf's height for a window `full` across: the strip at its own shape across the
    /// row's inner width less the esc cap and its gap (a strip the helper sent is sized to
    /// the frame it named, the waiting strip takes the last one seen — a Mac's DFR need not
    /// be 2170 x 60) — at least 26 points so its line stays legible, the padding above and
    /// below it, and the depth lip under the face. The typing loupe leaves the popup and its
    /// gap their place (SessionView's `loupeRoom`).
    static func height(full: CGSize, strip: TouchBarRelay.Strip?) -> CGFloat {
        layout(full: full, strip: strip).height
    }

    var body: some View {
        let landscape = full.width > full.height
        let layout = Self.layout(full: full, strip: relay.strip ?? relay.lastStrip)
        if let strip = relay.strip {
            placed(TouchBarStrip(strip: strip, landscape: landscape, layout: layout),
                   width: layout.width, height: layout.height)
        } else if !relay.noticeShown {
            placed(TouchBarWaitingStrip(text: Self.waitingText(relay.helper), landscape: landscape,
                                        layout: layout, onShown: { relay.noticeShownNow() }),
                   width: layout.width, height: layout.height)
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
