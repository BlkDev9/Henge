import SwiftUI
import UIKit

/// A surface that works like a Mac's trackpad — it is one: the engine presents it on
/// the Mac's USB bus as a Magic Trackpad 2, so the Mac's own multitouch engine sees
/// the fingers: two scroll, three swipe between Spaces and to Mission Control, four
/// show the session's hidden controls. Or, in touch screen mode (Settings > The Mac's
/// Pointer), the Mac sees a HID touch screen instead and its own touch engine reads the
/// fingers: a tap clicks where it lands and a held finger drags, both without help here.
///
/// Clicking depends on the input mode (Settings > Trackpad):
///  - Touchscreen: the surface itself clicks. A quick tap is a left click, a quick
///    two-finger tap is a right click, and touching then holding presses the button
///    down so moving drags. These go out as mouse buttons alongside the pad's fingers.
///  - Volume buttons: the surface only points and gestures; the clicks live on the
///    volume keys (VolumeClicks), so a tap here does nothing.
///  - Touch screen: one finger moves the Mac's pointer (the touch screen's own pointer
///    face), a two-finger drag scrolls the window under it, and the surface clicks and
///    right-clicks until macOS takes the digitizer's contacts itself (27, which the
///    guest's helper reports); then the Mac's own touch engine makes the clicks, and a
///    click here too would be a double click.
/// Only fingers count: a real trackpad or mouse goes through HardwareMouse.
struct Trackpad: UIViewRepresentable {
    /// Four fingers tapped together: the session shows its hidden controls.
    static let revealTap = Notification.Name("henge.trackpad.revealTap")

    func makeUIView(context: Context) -> Surface { Surface() }
    func updateUIView(_ view: Surface, context: Context) {}

    final class Surface: UIView, UIPointerInteractionDelegate {
        /// The emulated pad's sensor, in the Magic Trackpad 2's own units.
        private static let sensorW: Int32 = 8134
        private static let sensorH: Int32 = 5206
        private static let holdTime: TimeInterval = 0.4
        private static let tapTime: TimeInterval = 0.3
        private static let tapDistance: CGFloat = 8
        private static let scrollStep: CGFloat = 12 /* points of finger travel a wheel line */

        private struct Finger { var touch: UITouch; var id: Int32 }

        private var fingers: [Finger] = []
        private var freeIds = Set<Int32>(1...5) /* a touch screen reports five fingers at most */
        private var started = Date()
        private var travelled: CGFloat = 0
        private var mostFingers = 0
        private var touchesLogged = 0

        /* Touchscreen-mode clicking and scrolling. */
        private var holding = false
        private var holdTimer: Timer?
        private let buzz = UIImpactFeedbackGenerator(style: .medium)
        private var scrollRest: CGFloat = 0 /* wheel lines not yet whole */
        private var scrollX: CGFloat = 0    /* where the two fingers were, for the scroll */
        private var scrollY: CGFloat = 0
        /// Clicks come from here whenever the Mac is not making them itself. On the pad that is
        /// the Touchscreen input mode. On the touch screen it is until macOS takes the digitizer's
        /// contacts (27's own touch engine, which the guest's helper reports): after that a tap
        /// clicks in the Mac itself, and a click here as well would be a double click.
        private var tapsClick: Bool {
            if MacPointer.current == .touchscreen { return !Sharing.nativeTouch }
            return VolumeClicks.inputMode == .touchscreen
        }
        /// Two fingers on the touch screen while the Mac is only using its pointer face: that
        /// is a scroll, not a drag of the pointer (the engine keeps the pointer still).
        private var scrolls: Bool {
            MacPointer.current == .touchscreen && !Sharing.nativeTouch && fingers.count >= 2
        }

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
        /// trackpad, or at the screen position it is over for a touch screen.
        private func point(_ t: UITouch) -> (Int32, Int32) {
            let p = t.location(in: self)
            let w = max(Double(bounds.width), 1), h = max(Double(bounds.height), 1)
            if MacPointer.current == .touchscreen { /* the whole screen: a finger lands where it is */
                return (Int32(min(max(Double(p.x) / w, 0), 1) * 32767),
                        Int32(min(max(Double(p.y) / h, 0), 1) * 32767))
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

        /* A touch sample's own clock, in ms. The guest derives finger speed from the
           timestamp deltas, so reports must carry the sample time, not the moment we
           process the event -- otherwise a burst of samples reads as one enormous flick
           and scroll inertia goes wild on release. */
        private static func ms(_ t: TimeInterval) -> UInt32 { UInt32(truncatingIfNeeded: Int(t * 1000)) }

        override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
            let touches = touches.filter { $0.type != .indirectPointer }
            guard !touches.isEmpty else { return }
            scrollX = 0 /* a new finger: measure the scroll from where it lands */
            scrollY = 0
            if fingers.isEmpty {
                started = Date()
                travelled = 0
                mostFingers = 0
                if tapsClick { buzz.prepare() }
            }
            for t in touches {
                guard let id = freeIds.min() else { break }
                freeIds.remove(id)
                fingers.append(Finger(touch: t, id: id))
                let (x, y) = point(t)
                henge_vm_touch(id, 0, x, y, Self.ms(t.timestamp))
                if touchesLogged < 12 {
                    touchesLogged += 1
                    HengeLog.log("input", "trackpad: finger \(id) down at \(x),\(y)")
                }
            }
            mostFingers = max(mostFingers, fingers.count)
            guard tapsClick else { return }
            if fingers.count >= 2 {
                cancelHold()
                if holding { /* a drag becomes a multi-finger gesture */
                    holding = false
                    henge_vm_mouse_button(0, 0)
                }
            } else {
                armHold()
            }
        }

        override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
            if scrolls { scroll(touches); return }
            var moved = false
            let ts = Self.ms(event?.timestamp ?? touches.first?.timestamp ?? 0)
            for t in touches where t.type != .indirectPointer {
                guard let i = fingers.firstIndex(where: { $0.touch == t }) else { continue }
                let now = t.location(in: self), before = t.previousLocation(in: self)
                travelled += abs(now.x - before.x) + abs(now.y - before.y)
                let (x, y) = point(t)
                henge_vm_touch(fingers[i].id, 1, x, y, ts)
                moved = true
            }
            /* Moving means pointing or a gesture, not a tap or a press-to-drag. */
            if tapsClick && travelled >= Self.tapDistance && !holding { cancelHold() }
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
                } else if quick && still {
                    if mostFingers == 1 {
                        if tapsClick { click(0) } /* a tap is a left click (a touch screen clicks itself) */
                    } else if mostFingers == 2 { click(1) } /* a two-finger tap is a right click */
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

        /// Two fingers as the Mac's scroll wheel: the page follows them, one line for every
        /// scrollStep points they travel, the same wheel a mouse sends. Their motion is not
        /// passed on as touches, so the pointer stays where the first finger left it.
        private func scroll(_ touches: Set<UITouch>) {
            let points = fingers.map { $0.touch.location(in: self) }
            guard points.count >= 2 else { return }
            let x = points.map(\.x).reduce(0, +) / CGFloat(points.count)
            let y = points.map(\.y).reduce(0, +) / CGFloat(points.count)
            let movedY = scrollY == 0 ? 0 : y - scrollY
            let movedX = scrollX == 0 ? 0 : x - scrollX
            scrollX = x
            scrollY = y
            /* A scroll is a gesture, never a tap: without this a quick flick would still
               count as two fingers down and up, and right-click. */
            travelled += abs(movedX) + abs(movedY)
            guard movedY != 0 else { return }
            scrollRest += movedY / Self.scrollStep
            let lines = scrollRest.rounded(.towardZero)
            guard lines != 0 else { return }
            scrollRest -= lines
            henge_vm_mouse_scroll(0, Int32(Double(lines)))
        }

        /// A finger that stays put presses the left button down, so moving it drags.
        private func armHold() {
            cancelHold()
            let timer = Timer(timeInterval: Self.holdTime, repeats: false) { [weak self] _ in
                guard let self, self.fingers.count == 1, self.travelled < Self.tapDistance else { return }
                self.holding = true
                henge_vm_mouse_button(0, 1)
                self.buzz.impactOccurred()
            }
            RunLoop.main.add(timer, forMode: .common)
            holdTimer = timer
        }

        private func cancelHold() {
            holdTimer?.invalidate()
            holdTimer = nil
        }
    }
}

/// What the Mac sees the touch surface as on its USB bus (Settings > The Mac's Pointer):
/// a Magic Trackpad 2, whose own multitouch engine turns fingers into pointing, scrolling
/// and gestures, or a touch screen, which macOS 27 handles itself — CoreHID reads the
/// digitizer's contacts, so a tap clicks where it lands and a held finger drags. A Mac
/// that has started keeps the device it started with.
enum MacPointer: String, CaseIterable {
    case trackpad, touchscreen
    static let key = "henge.mac.pointer"
    static var current: MacPointer { MacPointer(rawValue: UserDefaults.standard.string(forKey: key) ?? "") ?? .trackpad }

    /// Before a Mac starts (SessionView).
    static func apply() {
        henge_vm_set_pointer_mode(current == .touchscreen ? Int32(HENGE_POINTER_TOUCHSCREEN) : Int32(HENGE_POINTER_TRACKPAD))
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