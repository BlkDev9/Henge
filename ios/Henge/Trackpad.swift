import SwiftUI
import UIKit

/// A surface that works like a Mac's trackpad — it is one: the engine presents it on
/// the Mac's USB bus as a Magic Trackpad 2, so the Mac's own multitouch engine sees
/// the fingers: two scroll, three swipe between Spaces and to Mission Control, four
/// show the session's hidden controls.
///
/// Clicking depends on the input mode (Settings > Trackpad):
///  - Touchscreen: the surface itself clicks. A quick tap is a left click, a quick
///    two-finger tap is a right click, and pressing while standing still (or close
///    to it) is a right click too; holding down and moving drags. These go out as
///    mouse buttons alongside the pad's fingers.
///  - Volume buttons: the surface only points and gestures; the clicks live on the
///    volume keys (VolumeClicks), so a tap here does nothing.
/// Only fingers count: a real trackpad or mouse goes through HardwareMouse.
struct Trackpad: UIViewRepresentable {
    /// Four fingers tapped together: the session shows its hidden controls.
    static let revealTap = Notification.Name("henge.trackpad.revealTap")

    /// Where the Mac's screen sits inside this view, in the view's own points: nil means
    /// the view is the screen (portrait, where layout.touch == layout.screen). In the
    /// fullscreen layouts the touch view still spans the whole window while the layer
    /// letterboxes or the zoom pans it, so the touch screen's 0..32767 range has to be
    /// taken over this rect, not over the view: over the view, a tap lands offset by the
    /// letterbox border (and scaled wrong in zoom).
    var imageRect: CGRect? = nil
    /// Whether a finger on the screen reaches the Mac: the keyboard is up (the typing
    /// loupe is what the screen is for then), and until it goes the pad takes no
    /// touches — a thumb resting on the screen must not move the Mac's pointer under
    /// the loupe. See Surface.acceptsTouches.
    var acceptsTouches: Bool = true

    func makeUIView(context: Context) -> Surface { Surface() }
    func updateUIView(_ view: Surface, context: Context) {
        view.imageRect = imageRect
        view.acceptsTouches = acceptsTouches
    }

    final class Surface: UIView, UIPointerInteractionDelegate {
        /// Set from the representable on every update; see Trackpad.imageRect.
        var imageRect: CGRect?
        /// Set from the representable on every update; see Trackpad.acceptsTouches.
        var acceptsTouches = true {
            didSet { if !acceptsTouches { releaseFingers() } }
        }
        /// The emulated pad's sensor, in the Magic Trackpad 2's own units.
        private static let sensorW: Int32 = 8134
        private static let sensorH: Int32 = 5206
        private static let holdTime: TimeInterval = 0.4
        private static let tapTime: TimeInterval = 0.3
        private static let tapDistance: CGFloat = 8

        private struct Finger { var touch: UITouch; var id: Int32 }

        private var fingers: [Finger] = []
        private var freeIds = Set<Int32>(1...5) /* a touch screen reports five fingers at most */
        private var started = Date()
        private var travelled: CGFloat = 0
        private var mostFingers = 0
        private var touchesLogged = 0

        /* Two-finger scrolling on the absolute-pointer face: the touch-screen pointer
           mode without the native touchscreen. Two fingers do not drag the pointer;
           their travel becomes wheel notches for the guest's virtio mouse. */
        private var scrolling = false
        private var centroid: CGPoint?
        private var scrollLeftover = CGPoint.zero
        private static let scrollPixelsPerNotch: CGFloat = 14

        /* Touchscreen-mode clicking: a still press becomes a right click on lift;
           moving while held after it arms presses the left button down for a drag. */
        private var holding = false
        private var held = false
        private var holdTimer: Timer?
        private let buzz = UIImpactFeedbackGenerator(style: .medium)
        private var tapsClick: Bool { MacPointer.current == .touchscreen || VolumeClicks.inputMode == .touchscreen }

        override init(frame: CGRect) {
            super.init(frame: frame)
            isMultipleTouchEnabled = true
            backgroundColor = .clear
            addInteraction(UIPointerInteraction(delegate: self))
        }

        /// Over the Mac there is only the Mac's pointer, if iPadOS hasn't locked its own away.
        func pointerInteraction(_ interaction: UIPointerInteraction, styleFor region: UIPointerRegion) -> UIPointerStyle? { .hidden() }

        required init?(coder: NSCoder) { fatalError("made in code") }

        /// Where the finger is on the pointer device, in its units: on the pad's sensor for a
        /// trackpad, or at the screen position it is over for a touch screen. The touch
        /// screen's range is the visible screen's rect inside the view (imageRect, when the
        /// layout letterboxes or zooms it inside a full-window touch view), clamped to it:
        /// a finger off the screen reports the nearest edge, not a place past it.
        private func sensor(_ t: UITouch) -> (Int32, Int32) {
            let p = t.location(in: self)
            let w = max(Double(bounds.width), 1), h = max(Double(bounds.height), 1)
            if MacPointer.current == .touchscreen {
                let r = imageRect ?? CGRect(x: 0, y: 0, width: w, height: h)
                let rw = max(Double(r.width), 1), rh = max(Double(r.height), 1)
                return (Int32(min(max((Double(p.x) - Double(r.minX)) / rw, 0), 1) * 32767),
                        Int32(min(max((Double(p.y) - Double(r.minY)) / rh, 0), 1) * 32767))
            }
            // One scale for both axes. The view and the pad's sensor are different
            // shapes, so stretching the view to fill the sensor would make a finger
            // move the pointer further on one axis than the other. Map the view to a
            // centred part of the sensor at a single scale instead.
            let scale = min(Double(Self.sensorW) / w, Double(Self.sensorH) / h)
            let x = (Double(p.x) - w / 2) * scale + Double(Self.sensorW) / 2
            let y = (Double(p.y) - h / 2) * scale + Double(Self.sensorH) / 2
            return (Int32(min(max(x, 0), Double(Self.sensorW))),
                    Int32(min(max(y, 0), Double(Self.sensorH))))
        }

        /// Two fingers on the absolute-pointer face scroll instead of dragging the
        /// pointer. Returns true when this move belongs to the scroll, so the caller
        /// skips the contact reports that would move the pointer.
        private func scrollIfNeeded() -> Bool {
            let points = fingers.map { $0.touch.location(in: self) }
            guard points.count >= 2 else { return false }
            let sum = points.reduce(CGPoint.zero) { CGPoint(x: $0.x + $1.x, y: $0.y + $1.y) }
            let current = CGPoint(x: sum.x / CGFloat(points.count), y: sum.y / CGFloat(points.count))
            guard let previous = centroid else {
                centroid = current
                return scrolling
            }
            let dx = current.x - previous.x, dy = current.y - previous.y
            centroid = current
            if !scrolling {
                /* A two-finger tap must stay a right click: only travel starts a scroll. */
                guard abs(dx) + abs(dy) > 2 else { return false }
                scrolling = true
            }
            travelled += abs(dx) + abs(dy)
            /* Natural scrolling: fingers up (negative y) move the content up, a negative
               wheel notch; fingers right scroll left. */
            scrollLeftover.x += -dx / Self.scrollPixelsPerNotch
            scrollLeftover.y += dy / Self.scrollPixelsPerNotch
            let ix = Int(scrollLeftover.x.rounded(.towardZero))
            let iy = Int(scrollLeftover.y.rounded(.towardZero))
            scrollLeftover.x -= CGFloat(ix)
            scrollLeftover.y -= CGFloat(iy)
            if ix != 0 || iy != 0 { henge_vm_mouse_scroll(Int32(ix), Int32(iy)) }
            return true
        }

        /* A touch sample's own clock, in ms. The guest derives finger speed from the
           timestamp deltas, so reports must carry the sample time, not the moment we
           process the event -- otherwise a burst of samples reads as one enormous flick
           and scroll inertia goes wild on release. */
        private static func ms(_ t: TimeInterval) -> UInt32 { UInt32(truncatingIfNeeded: Int(t * 1000)) }

        override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
            guard acceptsTouches else { return }
            let touches = touches.filter { $0.type != .indirectPointer }
            guard !touches.isEmpty else { return }
            if fingers.isEmpty {
                started = Date()
                travelled = 0
                mostFingers = 0
                scrolling = false
                centroid = nil
                scrollLeftover = .zero
                held = false
                if tapsClick { buzz.prepare() }
            }
            for t in touches {
                guard let id = freeIds.min() else { break }
                freeIds.remove(id)
                fingers.append(Finger(touch: t, id: id))
                /* On the touch screen a later finger lands where the first one is (for
                   the first finger itself, fingers[0] is it): the guest's pointer must
                   not jump to a second finger, and its tap still reads as a second
                   finger beside the first. Its own position says nothing. */
                let at = MacPointer.current == .touchscreen
                    ? sensor(fingers[0].touch) : sensor(t)
                henge_vm_touch(id, 0, at.0, at.1, Self.ms(t.timestamp))
                if touchesLogged < 12 {
                    touchesLogged += 1
                    HengeLog.log("input", "trackpad: finger \(id) down at \(at.0),\(at.1)")
                }
            }
            mostFingers = max(mostFingers, fingers.count)
            if fingers.count >= 2 { centroid = nil } /* wait for the first move to seed it */
            guard tapsClick else { return }
            if fingers.count >= 2 {
                cancelHold()
                held = false
                if holding { /* a drag becomes a multi-finger gesture */
                    holding = false
                    henge_vm_mouse_button(0, 0)
                }
            } else {
                armHold()
            }
        }

        override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
            var moved = false
            let ts = Self.ms(event?.timestamp ?? touches.first?.timestamp ?? 0)
            /* A drag with the iPad's own pointer, while it isn't locked: the Mac's pointer follows it. */
            if let t = touches.first(where: { $0.type == .indirectPointer }) { AbsolutePointer.move(to: t.location(in: nil)) }
            /* The keyboard is up: no finger reaches the Mac until it goes. */
            guard acceptsTouches else { return }
            /* Two fingers on the touch screen scroll the Mac; one finger points. */
            if MacPointer.current == .touchscreen, fingers.count >= 2, scrollIfNeeded() { return }
            for t in touches where t.type != .indirectPointer {
                guard let i = fingers.firstIndex(where: { $0.touch == t }) else { continue }
                let now = t.location(in: self), before = t.previousLocation(in: self)
                travelled += abs(now.x - before.x) + abs(now.y - before.y)
                /* On the touch screen a later finger reports where the first one is, for
                   as long as this is a tap (moves start the scroll, whose contacts are
                   skipped anyway): the pointer stays where the tap was planted. */
                let at = MacPointer.current == .touchscreen && i > 0
                    ? sensor(fingers[0].touch) : sensor(t)
                henge_vm_touch(fingers[i].id, 1, at.0, at.1, ts)
                moved = true
            }
            /* Moving means pointing or a gesture, not a tap; a press that already waited
               still long enough begins the drag now, and one that did not is no press. */
            if tapsClick && travelled >= Self.tapDistance && !holding {
                cancelHold()
                if held {
                    held = false
                    holding = true
                    henge_vm_mouse_button(0, 1)
                    buzz.impactOccurred()
                }
            }
            /* One frame with every finger that moved, so the guest sees a gesture's
               fingers move together rather than one at a time. */
            if moved { henge_vm_touch_frame(ts) }
        }

        override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) { lift(touches) }
        override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) { lift(touches) }

        private func lift(_ touches: Set<UITouch>) {
            var lifted: [Int32] = []
            fingers.removeAll { finger in
                guard touches.contains(finger.touch), finger.touch.type != .indirectPointer else { return false }
                freeIds.insert(finger.id)
                lifted.append(finger.id)
                return true
            }
            guard !lifted.isEmpty else { return }
            if fingers.count < 2 { scrolling = false; centroid = nil; scrollLeftover = .zero }
            let ts = Self.ms(touches.map(\.timestamp).max() ?? 0)
            for id in lifted { henge_vm_touch(id, 2, 0, 0, ts) }
            guard fingers.isEmpty else { return } /* fingers still down: the gesture goes on */
            /* The whole gesture is over. */
            if tapsClick || MacPointer.current == .touchscreen {
                cancelHold()
                let quick = Date().timeIntervalSince(started) < Self.tapTime
                let still = travelled < Self.tapDistance
                if holding {
                    holding = false
                    henge_vm_mouse_button(0, 0) /* let go of the drag */
                } else if held && still && mostFingers == 1 {
                    held = false
                    click(1)                    /* a still press held past the time is a right click */
                } else {
                    held = false
                    if quick && still {
                        if mostFingers == 1 {
                            if tapsClick { click(0) }      /* a tap is a left click (a touch screen clicks itself) */
                        } else if mostFingers == 2 { click(1) } /* a two-finger tap is a right click */
                    }
                }
            }
            if mostFingers >= 4, travelled < Self.tapDistance * 3, Date().timeIntervalSince(started) < Self.tapTime * 2 {
                NotificationCenter.default.post(name: Trackpad.revealTap, object: nil)
            }
            StickyKeys.shared.releaseAll()
        }

        /// A brief press of a mouse button: down then up.
        private func click(_ button: Int32) {
            henge_vm_mouse_button(button, 1)
            henge_vm_mouse_button(button, 0)
            buzz.impactOccurred()
        }

        /// A finger that stays put arms the press: lifting it then is a right click, and
        /// moving it while it stays down begins the left-button drag.
        private func armHold() {
            cancelHold()
            let timer = Timer(timeInterval: Self.holdTime, repeats: false) { [weak self] _ in
                guard let self, self.fingers.count == 1, self.travelled < Self.tapDistance, !self.holding else { return }
                self.held = true
            }
            RunLoop.main.add(timer, forMode: .common)
            holdTimer = timer
        }

        private func cancelHold() {
            holdTimer?.invalidate()
            holdTimer = nil
        }

        /// Lets go of every finger the Mac still sees, and of a held button: a finger
        /// that is down when the keyboard comes up must not leave a contact held in the
        /// guest (or a drag stuck down), and the fingers it moved are no longer its.
        private func releaseFingers() {
            guard !fingers.isEmpty || holding else { return }
            let ts = Self.ms(fingers.map(\.touch.timestamp).max() ?? 0)
            for finger in fingers { henge_vm_touch(finger.id, 2, 0, 0, ts) }
            if !fingers.isEmpty { henge_vm_touch_frame(ts) }
            for finger in fingers { freeIds.insert(finger.id) }
            fingers.removeAll()
            if holding {
                holding = false
                henge_vm_mouse_button(0, 0)
            }
            held = false
            cancelHold()
            scrolling = false
            centroid = nil
            scrollLeftover = .zero
        }
    }
}

/// One mouse button you can hold: down when touched, up when let go.
struct MouseButton: View {
    let title: String
    let button: Int32
    @State private var down = false

    var body: some View {
        Text(title)
            .font(.system(size: 15))
            .foregroundStyle(down ? Desk.text : Desk.dim)
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .background(down ? Desk.raised : Color.clear)
            .contentShape(Rectangle())
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { _ in
                        guard !down else { return }
                        down = true
                        henge_vm_mouse_button(button, 1)
                        UIImpactFeedbackGenerator(style: .light).impactOccurred()
                    }
                    .onEnded { _ in
                        down = false
                        henge_vm_mouse_button(button, 0)
                        StickyKeys.shared.releaseAll()
                    }
            )
            .accessibilityLabel(title)
    }
}
/// What the Mac sees the touch surface as on its USB bus (Settings > The Mac's Pointer):
/// a Magic Trackpad 2, whose own multitouch engine turns fingers into pointing, scrolling
/// and gestures, or a touch screen, which macOS 27 handles itself — the digitizer's
/// contacts arrive directly, so a tap clicks where it lands and a held finger drags. A Mac
/// that has started keeps the device it started with.
enum MacPointer: String, CaseIterable {
    case trackpad, touchscreen
    static let key = "henge.mac.pointer"
    static var current: MacPointer { MacPointer(rawValue: UserDefaults.standard.string(forKey: key) ?? "") ?? .trackpad }

    /// Before a Mac starts (SessionView).
    static func apply() {
        henge_vm_set_pointer_mode(current == .touchscreen ? HV_POINTER_TOUCHSCREEN : HV_POINTER_TRACKPAD)
    }
}
