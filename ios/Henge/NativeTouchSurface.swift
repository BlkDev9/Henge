import SwiftUI
import UIKit

/// Sends full snapshots of up to five contacts in the displayed Mac image.
/// The supplied rectangle is relative to this overlay, including zoom and letterboxing.
struct NativeTouchSurface: UIViewRepresentable {
    let imageRect: CGRect
    let revealsControls: Bool
    /// Whether a finger on the screen reaches the Mac: the keyboard is up (the typing
    /// loupe is what the screen is for then), and until it goes the screen takes no
    /// touches — a thumb resting on it must not move the Mac's pointer under the loupe.
    let acceptsTouches: Bool

    func makeUIView(context: Context) -> Surface { Surface() }
    func updateUIView(_ view: Surface, context: Context) {
        view.configure(imageRect, revealsControls: revealsControls, acceptsTouches: acceptsTouches)
    }
    static func dismantleUIView(_ view: Surface, coordinator: ()) { view.cancel() }

    final class Surface: UIView {
        private struct Finger {
            let touch: UITouch
            let id: UInt8
            var point: CGPoint
            let start: CGPoint
        }
        private var fingers: [Finger] = []
        private var imageRect = CGRect.zero
        private var generation: UInt32 = 0
        private var heartbeat: Timer?
        private var waitForLift = false
        private var held = Set<UITouch>()
        /// Set from the representable on every update; see NativeTouchSurface.acceptsTouches.
        private var acceptsTouches = true
        /// A later finger reports where the first one is while this is a tap: the
        /// guest's pointer must not jump to it, and the two-finger tap still reads
        /// as two fingers, side by side at the spot the first planted. Travel past
        /// a tap's worth (a scroll, a pinch, a Spaces swipe) un-ghosts them.
        private static let ghostTravel: CGFloat = 24
        private var unghosted = false
        private let controlsTap = UITapGestureRecognizer()

        override init(frame: CGRect) {
            super.init(frame: frame)
            isMultipleTouchEnabled = true
            backgroundColor = .clear
            controlsTap.numberOfTouchesRequired = 4
            controlsTap.allowedTouchTypes = [NSNumber(value: UITouch.TouchType.direct.rawValue)]
            controlsTap.cancelsTouchesInView = true
            controlsTap.isEnabled = false
            controlsTap.addTarget(self, action: #selector(revealControls))
            addGestureRecognizer(controlsTap)
        }
        required init?(coder: NSCoder) { fatalError("made in code") }

        func configure(_ rect: CGRect, revealsControls: Bool, acceptsTouches: Bool) {
            self.acceptsTouches = acceptsTouches
            if !acceptsTouches && !fingers.isEmpty { cancel() }
            /* Four fingers bring the controls back only while the screen takes touches. */
            if controlsTap.isEnabled != (revealsControls && acceptsTouches) {
                controlsTap.isEnabled = revealsControls && acceptsTouches
            }
            if imageRect != rect {
                cancel()
                // A layout change (the controls, a rotation) moves the image in the view, but the
                // guest's display keeps its shape. Resetting the guest's touch session for that
                // unplugged a ready touchscreen and asked the helper to set it up again; under a
                // full code cache the helper missed the new command and the session timed out.
                // Only a change of the display's shape is a new mapping.
                let oldAspect = imageRect.width / max(imageRect.height, 1)
                let newAspect = rect.width / max(rect.height, 1)
                if imageRect != .zero, abs(oldAspect - newAspect) > 0.01 {
                    hv_native_touch_reset()
                }
                imageRect = rect
                generation = hv_native_touch_epoch()
                waitForLift = !held.isEmpty
            }
            if heartbeat == nil {
                let timer = Timer(timeInterval: 0.1, repeats: true) { [weak self] _ in self?.send() }
                RunLoop.main.add(timer, forMode: .common)
                heartbeat = timer
            }
            send()
        }

        @objc private func revealControls() {
            cancel()
            NotificationCenter.default.post(name: Trackpad.revealTap, object: nil)
        }

        override func didMoveToWindow() {
            super.didMoveToWindow()
            if window == nil { cancel(); heartbeat?.invalidate(); heartbeat = nil }
        }

        func cancel() {
            fingers.removeAll()
            _ = hv_native_touch_submit(generation, nil, nil, nil, 0)
            waitForLift = !held.isEmpty
        }

        override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
            guard acceptsTouches else { return }
            let direct = touches.filter { $0.type == .direct }
            held.formUnion(direct)
            guard !waitForLift, hv_native_touch_status() == 2 else { waitForLift = true; return }
            if fingers.isEmpty { unghosted = false }
            for touch in direct where fingers.count < 5 {
                let point = touch.location(in: self)
                guard imageRect.contains(point) else { continue }
                let id = (UInt8(1)...UInt8(127)).first { candidate in !fingers.contains { $0.id == candidate } }!
                fingers.append(Finger(touch: touch, id: id, point: point, start: point))
            }
            send()
        }

        override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
            guard acceptsTouches, !waitForLift else { return }
            for index in fingers.indices where touches.contains(fingers[index].touch) {
                fingers[index].point = fingers[index].touch.location(in: self)
                let dx = fingers[index].point.x - fingers[index].start.x
                let dy = fingers[index].point.y - fingers[index].start.y
                if abs(dx) + abs(dy) > Self.ghostTravel { unghosted = true }
            }
            send()
        }
        override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) { lift(touches) }
        override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) { cancel(); lift(touches) }
        private func lift(_ touches: Set<UITouch>) {
            held.subtract(touches)
            fingers.removeAll { touches.contains($0.touch) }
            if held.isEmpty { waitForLift = false }
            send()
        }
        private func send() {
            guard imageRect.width > 0, imageRect.height > 0 else { return }
            if generation != hv_native_touch_epoch() {
                fingers.removeAll(); waitForLift = !held.isEmpty
                generation = hv_native_touch_epoch()
            }
            let ids = fingers.map(\.id)
            if !ids.isEmpty { henge_vm_cursor_source(1) }
            /* A later finger's sent position is the first finger's while this is a tap. */
            let points = fingers.map { finger -> CGPoint in
                let ghost = !unghosted, first = finger.id == fingers[0].id
                let at = ghost && !first ? fingers[0].point : finger.point
                return at
            }
            let x = points.map { min(1, max(0, Double(($0.x-imageRect.minX)/imageRect.width))) }
            let y = points.map { min(1, max(0, Double(($0.y-imageRect.minY)/imageRect.height))) }
            _ = hv_native_touch_submit(generation, ids, x, y, ids.count)
        }
    }
}
